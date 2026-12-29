// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
/* Guest file system: PS4 mount points mapped onto host directories.
 *   /app0, /hostapp  -> game package root (read-only by convention)
 *   /temp0, /download0, /data, and mounts added by SaveData -> user directory
 * Guest descriptors are small integers in our own table; stdio 0-2 pass through.
 * Paths containing ".." components are rejected rather than normalized. */
#define _GNU_SOURCE
#include "runtime.h"
#include "../gpu/shim/bb_env.h"
#include "gpu/bbcoop_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
#define MAX_FILES 1024
#define MAX_MOUNTS 64 /* app0, 16 save data slots, 16 add-ons and the rest */

typedef struct { int64_t sec, nsec; } GuestTimespec;
typedef struct {
    uint32_t dev, ino;
    uint16_t mode, nlink;
    uint32_t uid, gid, rdev;
    GuestTimespec atime, mtime, ctime;
    int64_t size, blocks;
    uint32_t blksize, flags, gen;
    int32_t lspare;
    GuestTimespec birthtime;
} GuestStat;
_Static_assert(sizeof(GuestStat)==120,"FreeBSD stat layout");

typedef struct { char *names; size_t count, *offsets; unsigned char *types; } Listing;
/* commit: a save file opened for writing is written to a temporary copy (temp), which replaces
 * the file (commit) in one rename when closed: a crash or a kill mid-save leaves the old file. */
typedef struct { int used, host, dirty; Listing *dir; size_t position; char path[512]; char *commit, *temp; } File;
typedef struct { char guest[64]; char host[512]; } Mount;
static File files[MAX_FILES];
static Mount mounts[MAX_MOUNTS];
static size_t mount_count, opens, reads, writes, missing;
static uint64_t bytes_read;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;

static int save_path(const char *p) { return p && !strncmp(p,"/savedata",9); }
static int temp_name(const char *name) {
    size_t n=strlen(name);
    return n>6 && !strcmp(name+n-6,".bbtmp");
}
/* Copies left by a crash (none of them open): removed when their directory is mounted. */
static void remove_stale_temps(const char *dir,int depth) {
    DIR *d=opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e=readdir(d));) {
        if (e->d_name[0]=='.') continue;
        char path[1024];
        if ((size_t)snprintf(path,sizeof(path),"%s/%s",dir,e->d_name)>=sizeof(path)) continue;
        if (temp_name(e->d_name)) {
            int open_now=0;
            for (int i=3;i<MAX_FILES;++i) if (files[i].used && files[i].temp && !strcmp(files[i].temp,path)) open_now=1;
            if (!open_now && !unlink(path)) printf("Runtime: removed %s (a save interrupted earlier; the file it would have replaced is intact)\n",path);
        } else if (depth<4 && e->d_type==DT_DIR) remove_stale_temps(path,depth+1);
    }
    closedir(d);
}

int runtime_file_mount(const char *guest,const char *host) {
    pthread_mutex_lock(&lock);
    for (size_t i=0;i<mount_count;++i) if (!strcmp(mounts[i].guest,guest)) {
        snprintf(mounts[i].host,sizeof(mounts[i].host),"%s",host);
        pthread_mutex_unlock(&lock); return 0;
    }
    if (mount_count==MAX_MOUNTS || strlen(guest)>=64 || strlen(host)>=512) { pthread_mutex_unlock(&lock); return -1; }
    snprintf(mounts[mount_count].guest,64,"%s",guest);
    snprintf(mounts[mount_count].host,512,"%s",host);
    ++mount_count;
    if (save_path(guest)) remove_stale_temps(host,0);
    pthread_mutex_unlock(&lock);
    return 0;
}
void runtime_file_unmount(const char *guest) {
    pthread_mutex_lock(&lock);
    for (size_t i=0;i<mount_count;++i) if (!strcmp(mounts[i].guest,guest)) {
        mounts[i]=mounts[--mount_count]; break;
    }
    pthread_mutex_unlock(&lock);
}
static char user_root[512]="user";
const char *runtime_file_user_dir(void) { return user_root; }
static void (*flight_recorder_hook)(const char *category, const char *detail);
void runtime_set_flight_recorder(void (*fn)(const char *category, const char *detail)) {
    __atomic_store_n(&flight_recorder_hook, fn, __ATOMIC_RELEASE);
}
void runtime_flight_record(const char *category, const char *detail) {
    void (*fn)(const char *, const char *) = __atomic_load_n(&flight_recorder_hook, __ATOMIC_ACQUIRE);
    if (fn) fn(category, detail);
}
static int is_interesting_asset_path(const char *guest) {
    if (!guest || !*guest) return 0;
    if (!strncmp(guest, "/savedata", 9)) return 1;
    const size_t n = strlen(guest);
    static const char *const exts[] = {
        ".dcx", ".bnd", ".chrbnd", ".objbnd", ".partsbnd", ".mapbnd", ".texbnd",
        ".tpfbhd", ".flver", ".hkx", ".gfx", ".param", ".fmg", ".msb", ".fev", ".fsb"
    };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); ++i) {
        const size_t k = strlen(exts[i]);
        if (n >= k && !strcasecmp(guest + n - k, exts[i])) return 1;
    }
    return 0;
}
/* bbport: the character's save the game is using (userdata0000..userdata0009, one per character;
 * userdata0010 holds the system data): the last such file it opened. Loading a character reads
 * its file and the game then writes only that one. Kept per host folder, for the BBSC kit's
 * journal and its restore (gpu/shim/bbport_kit_restore). */
static pthread_mutex_t slot_lock=PTHREAD_MUTEX_INITIALIZER;
static int active_slot=-1;
static char active_dir[1024];
static void note_save_slot(const char *host) {
    const char *name=strrchr(host,'/');
    unsigned slot;
    char tail;
    if (!name || sscanf(name+1,"userdata%4u%c",&slot,&tail)!=1 || slot>9) return;
    pthread_mutex_lock(&slot_lock);
    active_slot=(int)slot;
    snprintf(active_dir,sizeof(active_dir),"%.*s",(int)(name-host),host);
    pthread_mutex_unlock(&slot_lock);
}
int runtime_savedata_active_slot(char *dir, size_t size) {
    pthread_mutex_lock(&slot_lock);
    const int slot=active_slot;
    if (dir && size) snprintf(dir,size,"%s",slot>=0 ? active_dir : "");
    pthread_mutex_unlock(&slot_lock);
    return slot;
}
void runtime_file_configure(const char *app0,const char *user) {
    char path[600];
    snprintf(user_root,sizeof(user_root),"%s",user);
    runtime_file_mount("/app0",app0);
    runtime_file_mount("/hostapp",app0);
    runtime_remote_configure(app0);
    const char *writable[]={"temp0","download0","data"};
    mkdir(user,0755);
    for (int i=0;i<3;++i) {
        snprintf(path,sizeof(path),"%s/%s",user,writable[i]);
        mkdir(path,0755);
        char guest[32]; snprintf(guest,sizeof(guest),"/%s",writable[i]);
        runtime_file_mount(guest,path);
    }
}
/* Resolve a guest path to a host path; returns 0 or a host errno. */
static int translate(const char *guest,char *out,size_t size) {
    if (!guest || !*guest) return ENOENT;
    char buffer[1024];
    if (guest[0]!='/') snprintf(buffer,sizeof(buffer),"/app0/%s",guest);
    else snprintf(buffer,sizeof(buffer),"%s",guest);
    for (const char *p=buffer;(p=strstr(p,".."));p+=2)
        if ((p==buffer || p[-1]=='/') && (p[2]==0 || p[2]=='/')) return EACCES;
    pthread_mutex_lock(&lock);
    size_t best=0; const Mount *m=NULL;
    for (size_t i=0;i<mount_count;++i) {
        size_t n=strlen(mounts[i].guest);
        if (!strncmp(buffer,mounts[i].guest,n) && (buffer[n]=='/' || !buffer[n]) && n>best) { best=n; m=&mounts[i]; }
    }
    int result=0;
    if (!m) result=ENOENT;
    else if ((size_t)snprintf(out,size,"%s%s",m->host,buffer+best)>=size) result=ENAMETOOLONG;
    pthread_mutex_unlock(&lock);
    if (result==ENOENT) fprintf(stderr,"Runtime: no mount for guest path %s\n",guest);
    /* BB_FILE_TRACE=1: every guest path the game opens, stats or checks (mods, missing files). */
    static int trace=-1;
    if (trace<0) { const char *t=bb_env("BB_FILE_TRACE"); trace=t && t[0]=='1'; }
    if (trace) printf("File trace: %s -> %s\n",guest,result ? "(no mount)" : out);
    return result;
}
/* D5 (M3-5): Positive + negative fix_case path cache (invalidated on create/rename/unlink/mkdir). */
#define CASE_CACHE_SLOTS 256
typedef struct {
    char in_path[1024];
    char out_path[1024];
    int found; /* 1 = positive hit, 0 = negative miss */
    uint64_t gen;
} CaseCacheSlot;
static pthread_mutex_t case_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static CaseCacheSlot case_cache[CASE_CACHE_SLOTS];
static uint64_t case_cache_gen = 1;
static unsigned case_cache_clock = 0;

static void invalidate_case_cache(void) {
    pthread_mutex_lock(&case_cache_lock);
    ++case_cache_gen;
    pthread_mutex_unlock(&case_cache_lock);
}

static unsigned case_cache_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; ++s) {
        h ^= (unsigned char)*s;
        h *= 16777619u;
    }
    return (unsigned)(h & (CASE_CACHE_SLOTS - 1));
}

/* The PS4's file system ignores case, and the game asks for lower-case names
 * (adhoc/font/dbgfont14h.ccm): files from mods or dumps made elsewhere keep their own case.
 * After a miss, the host path is matched component by component ignoring case; true when it was
 * corrected (same length: only case differs). Only on misses: no cost for found files. */
static int fix_case(char *path) {
    if (path[0]!='/') return 0;
    const size_t in_len = strlen(path);
    if (in_len >= 1024) return 0;
    const unsigned bucket = case_cache_hash(path);
    pthread_mutex_lock(&case_cache_lock);
    const uint64_t cur_gen = case_cache_gen;
    for (unsigned probe = 0; probe < 4; ++probe) {
        CaseCacheSlot *slot = &case_cache[(bucket + probe) & (CASE_CACHE_SLOTS - 1)];
        if (slot->gen == cur_gen && strcmp(slot->in_path, path) == 0) {
            int hit = slot->found;
            if (hit) memcpy(path, slot->out_path, in_len + 1);
            pthread_mutex_unlock(&case_cache_lock);
            return hit;
        }
    }
    pthread_mutex_unlock(&case_cache_lock);

    char out[1024]="", trial[1024], part[256];
    const char *p=path;
    int resolved = 1;
    while (*p) {
        while (*p=='/') ++p;
        if (!*p) break;
        const char *end=strchr(p,'/');
        size_t len=end ? (size_t)(end-p) : strlen(p);
        if (len>=sizeof(part)) { resolved = 0; break; }
        memcpy(part,p,len); part[len]=0;
        if ((size_t)snprintf(trial,sizeof(trial),"%s/%s",out,part)>=sizeof(trial)) { resolved = 0; break; }
        if (access(trial,F_OK)) {
            DIR *d=opendir(out[0] ? out : "/");
            if (!d) { resolved = 0; break; }
            int found=0;
            for (struct dirent *e;(e=readdir(d));)
                if (!strcasecmp(e->d_name,part)) { snprintf(trial,sizeof(trial),"%s/%s",out,e->d_name); found=1; break; }
            closedir(d);
            if (!found) { resolved = 0; break; }
        }
        memcpy(out,trial,strlen(trial)+1);
        p+=len;
    }
    int changed = resolved && strcmp(out,path)!=0 && strlen(out)==in_len;
    pthread_mutex_lock(&case_cache_lock);
    if (case_cache_gen == cur_gen) {
        unsigned idx = bucket;
        for (unsigned probe = 0; probe < 4; ++probe) {
            unsigned c = (bucket + probe) & (CASE_CACHE_SLOTS - 1);
            if (case_cache[c].gen != cur_gen) { idx = c; break; }
            if (probe == 3) idx = (bucket + (case_cache_clock++ & 3u)) & (CASE_CACHE_SLOTS - 1);
        }
        CaseCacheSlot *slot = &case_cache[idx];
        memcpy(slot->in_path, path, in_len + 1);
        if (changed) memcpy(slot->out_path, out, in_len + 1);
        else slot->out_path[0] = '\0';
        slot->found = changed;
        slot->gen = cur_gen;
    }
    pthread_mutex_unlock(&case_cache_lock);
    if (!changed) return 0;
    memcpy(path,out,in_len+1);
    return 1;
}
static int host_flags(int flags) {
    int r;
    switch (flags&3) { case 0: r=O_RDONLY; break; case 1: r=O_WRONLY; break; default: r=O_RDWR; }
    if (flags&0x4) r|=O_NONBLOCK;
    if (flags&0x8) r|=O_APPEND;
    if (flags&0x80) r|=O_SYNC;
    if (flags&0x200) r|=O_CREAT;
    if (flags&0x400) r|=O_TRUNC;
    if (flags&0x800) r|=O_EXCL;
    if (flags&0x20000) r|=O_DIRECTORY;
    return r|O_CLOEXEC;
}
static void free_listing(Listing *l) { if (l) { free(l->names); free(l->offsets); free(l->types); free(l); } }
static Listing *list_directory(const char *path) {
    DIR *d=opendir(path);
    if (!d) return NULL;
    Listing *l=calloc(1,sizeof(*l));
    size_t capacity=0,bytes=0,cap_names=0;
    struct dirent *e;
    while (l && (e=readdir(d))) {
        if (temp_name(e->d_name)) continue;
        size_t n=strlen(e->d_name)+1;
        if (l->count==capacity) {
            capacity=capacity ? capacity*2 : 64;
            l->offsets=realloc(l->offsets,capacity*sizeof(size_t));
            l->types=realloc(l->types,capacity);
        }
        if (bytes+n>cap_names) { cap_names=(bytes+n)*2; l->names=realloc(l->names,cap_names); }
        if (!l->offsets || !l->types || !l->names) { fputs("Out of memory listing directory\n",stderr); exit(1); }
        memcpy(l->names+bytes,e->d_name,n);
        l->offsets[l->count]=bytes;
        unsigned char type=e->d_type;
        if (type==DT_LNK || type==DT_UNKNOWN) {
            struct stat entry;
            if (!fstatat(dirfd(d),e->d_name,&entry,0))
                type=S_ISDIR(entry.st_mode) ? DT_DIR : S_ISREG(entry.st_mode) ? DT_REG : type;
        }
        l->types[l->count]=type==DT_DIR ? 4 : type==DT_REG ? 8 : type==DT_LNK ? 10 : 0;
        ++l->count; bytes+=n;
    }
    closedir(d);
    return l;
}
static void convert_stat(const struct stat *s,GuestStat *g) {
    memset(g,0,sizeof(*g));
    g->dev=(uint32_t)s->st_dev; g->ino=(uint32_t)s->st_ino;
    g->mode=(uint16_t)s->st_mode; g->nlink=(uint16_t)s->st_nlink;
    g->size=s->st_size; g->blocks=s->st_blocks; g->blksize=(uint32_t)s->st_blksize;
    g->atime=(GuestTimespec){s->st_atim.tv_sec,s->st_atim.tv_nsec};
    g->mtime=(GuestTimespec){s->st_mtim.tv_sec,s->st_mtim.tv_nsec};
    g->ctime=(GuestTimespec){s->st_ctim.tv_sec,s->st_ctim.tv_nsec};
    g->birthtime=g->ctime;
}
static File *get(int fd) {
    if (fd<3 || fd>=MAX_FILES || !files[fd].used) return NULL;
    return &files[fd];
}
/* BB_AUDIO_TRACE=1: sound file opens and failed reads (missing game sounds). */
static int audio_trace(void) { static int v=-1; if (v<0) { const char *e=bb_env("BB_AUDIO_TRACE"); v=e && e[0]=='1'; } return v; }
/* BB_SAVE_TRACE=1: every operation on save files (/savedataN). */
static int save_trace(void) { static int v=-1; if (v<0) { const char *e=bb_env("BB_SAVE_TRACE"); v=e && e[0]=='1'; } return v; }
/* Game mounts (including linked mod overlays) are read-only. Saves use other mounts. */
static int game_path(const char *p) {
    if (!p || !*p) return 0;
    if (*p!='/') return 1;
    return (!strncmp(p,"/app0",5) && (!p[5] || p[5]=='/')) ||
           (!strncmp(p,"/hostapp",8) && (!p[8] || p[8]=='/'));
}
/* Saves (/savedataN): see File. The copy starts as the old file unless the open truncates. */
static unsigned temp_serial;
static int copy_contents(int from,int to) {
    char buffer[65536];
    for (;;) {
        ssize_t n=read(from,buffer,sizeof(buffer));
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return n<0 ? -1 : 0;
        for (ssize_t done=0; done<n;) {
            ssize_t w=write(to,buffer+done,(size_t)(n-done));
            if (w<0 && errno==EINTR) continue;
            if (w<0) return -1;
            done+=w;
        }
    }
}
/* A save file open for writing is its copy to the operations by path too (the game stats the
 * file it is writing, which may not exist yet: it renames the old one to its backup first). */
static void current_copy(char *path,size_t size,int write) {
    pthread_mutex_lock(&lock);
    for (int i=3;i<MAX_FILES;++i)
        if (files[i].used && files[i].commit && !strcmp(files[i].commit,path)) { snprintf(path,size,"%s",files[i].temp); files[i].dirty|=write; break; }
    pthread_mutex_unlock(&lock);
}
/* Returns the descriptor of the copy, or -(errno). */
static int open_for_commit(const char *path,const char *source,int flags,int mode,char **commit,char **temp) {
    int hf=host_flags(flags);
    struct stat s;
    int exists=!stat(source,&s);
    if (exists && !S_ISREG(s.st_mode)) { int h=open(path,hf,mode ? mode : 0644); return h<0 ? -errno : h; }
    if (exists && (hf&O_CREAT) && (hf&O_EXCL)) return -EEXIST;
    if (!exists && !(hf&O_CREAT)) return -ENOENT;
    size_t n=strlen(path)+32;
    char *t=malloc(n), *c=strdup(path);
    if (!t || !c) { free(t); free(c); return -ENOMEM; }
    snprintf(t,n,"%s.%u.bbtmp",path,__atomic_add_fetch(&temp_serial,1,__ATOMIC_RELAXED));
    int out=open(t,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,exists ? (int)(s.st_mode&07777) : mode ? mode : 0644);
    int e=out<0 ? errno : 0;
    if (!e && exists && !(hf&O_TRUNC)) {
        int in=open(source,O_RDONLY|O_CLOEXEC);
        if (in<0 || copy_contents(in,out)) e=errno ? errno : EIO;
        if (in>=0) close(in);
    }
    if (out>=0) close(out);
    int host=e ? -1 : open(t,hf&~(O_CREAT|O_EXCL|O_TRUNC));
    if (host<0) {
        if (!e) e=errno;
        unlink(t); free(t); free(c);
        return -e;
    }
    *commit=c; *temp=t;
    return host;
}
static void sync_directory(const char *file) {
    char dir[1024];
    snprintf(dir,sizeof(dir),"%s",file);
    char *slash=strrchr(dir,'/');
    if (!slash) return;
    *slash=0;
    int d=open(dir,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (d>=0) { fsync(d); close(d); }
}
static int fast_load_enabled(void) {
    static int cached=-1;
    int v=__atomic_load_n(&cached,__ATOMIC_RELAXED);
    if (v<0) {
        v=bb_env_off("BB_FAST_LOAD") ? 0 : 1;
        __atomic_store_n(&cached,v,__ATOMIC_RELAXED);
    }
    return v;
}
#define ASYNC_SYNC_CAP 64
typedef struct { int fd; char *path; } AsyncSyncItem;
static AsyncSyncItem async_sync_q[ASYNC_SYNC_CAP];
static size_t async_sync_head, async_sync_count;
static int async_sync_started, async_sync_busy;
static pthread_mutex_t async_sync_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t async_sync_cv=PTHREAD_COND_INITIALIZER;
static pthread_cond_t async_sync_done_cv=PTHREAD_COND_INITIALIZER;
static void *async_sync_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&async_sync_lock);
        while (!async_sync_count) {
            async_sync_busy=0;
            pthread_cond_broadcast(&async_sync_done_cv);
            pthread_cond_wait(&async_sync_cv,&async_sync_lock);
        }
        AsyncSyncItem item=async_sync_q[async_sync_head];
        async_sync_head=(async_sync_head+1)%ASYNC_SYNC_CAP;
        --async_sync_count;
        async_sync_busy=1;
        pthread_mutex_unlock(&async_sync_lock);
        if (item.fd>=0) { fsync(item.fd); close(item.fd); }
#ifdef _WIN32
        else if (item.path) bb_fsync_path(item.path);
#endif
        if (item.path) { sync_directory(item.path); free(item.path); }
    }
    return NULL;
}
void runtime_file_drain_sync(void) {
    pthread_mutex_lock(&async_sync_lock);
    while (async_sync_count || async_sync_busy)
        pthread_cond_wait(&async_sync_done_cv,&async_sync_lock);
    pthread_mutex_unlock(&async_sync_lock);
}
static void drain_async_sync(void) { runtime_file_drain_sync(); }
void runtime_file_async_sync(int sync_fd, const char *path) {
    char *copy=path ? strdup(path) : NULL;
    pthread_mutex_lock(&async_sync_lock);
    if (!async_sync_started) {
        pthread_t th;
        if (!pthread_create(&th,NULL,async_sync_worker,NULL)) {
            pthread_detach(th);
            async_sync_started=1;
            atexit(drain_async_sync);
        }
    }
    if (!async_sync_started || async_sync_count==ASYNC_SYNC_CAP) {
        pthread_mutex_unlock(&async_sync_lock);
        if (sync_fd>=0) { fsync(sync_fd); close(sync_fd); }
#ifdef _WIN32
        else if (copy) bb_fsync_path(copy);
#endif
        if (copy) { sync_directory(copy); free(copy); }
        return;
    }
    size_t tail=(async_sync_head+async_sync_count)%ASYNC_SYNC_CAP;
    async_sync_q[tail]=(AsyncSyncItem){sync_fd,copy};
    ++async_sync_count;
    pthread_cond_signal(&async_sync_cv);
    pthread_mutex_unlock(&async_sync_lock);
}
static int commit_file(const File *f) {
    if (!f->dirty) { close(f->host); unlink(f->temp); return 0; } /* opened for writing, not written */
    if (fast_load_enabled()) {
#ifndef _WIN32
        int sfd=dup(f->host);
#else
        int sfd=-1;
#endif
        int e=close(f->host) ? errno : 0;
        if (!e && rename(f->temp,f->commit)) e=errno;
        if (e) {
            if (sfd>=0) close(sfd);
            fprintf(stderr,"Runtime: save file %s not replaced (%s); the old one is kept\n",f->path,strerror(e));
            unlink(f->temp);
            return -e;
        }
        runtime_file_async_sync(sfd,f->commit);
        runtime_flight_record("SAVE_SYNC", f->path);
        return 0;
    }
    int e=fsync(f->host) ? errno : 0;
    close(f->host);
    if (!e && rename(f->temp,f->commit)) e=errno;
    if (e) {
        fprintf(stderr,"Runtime: save file %s not replaced (%s); the old one is kept\n",f->path,strerror(e));
        unlink(f->temp);
        return -e;
    }
    sync_directory(f->commit);
    runtime_flight_record("SAVE_SYNC", f->path);
    return 0;
}
/* The game's option pages (menu/optionsetting.gfx, Scaleform): the ControllSetting layout
 * (sprite "_Option_ItemList_71", rows Item_0_0 .. Item_6_0) stacks its rows upwards, a later row
 * drawn over an earlier one, and a row's pop-up list showed the rows below it through. The port's
 * settings page (gpu/shim/bbport_game_menu.cpp) has pop-up rows there: the copy the game reads has
 * these rows' depths reversed, as the game's own LanguageSetting layout (made for pop-up rows)
 * has them. Only those depths change; anything unexpected in the file: the file as it is.
 * BB_GAME_MENU=0 (no port pages) leaves it alone too. */
typedef struct { const uint8_t *p; size_t bit; } Bits;
static unsigned bits_read(Bits *b,int n) {
    unsigned v=0;
    while (n--) { v=v<<1 | ((b->p[b->bit>>3]>>(7-(b->bit&7)))&1); ++b->bit; }
    return v;
}
static int bits_read_signed(Bits *b,int n) {
    if (n<=0) return 0;
    unsigned v=bits_read(b,n);
    if (v & (1u<<(n-1))) v |= ~0u<<n;
    return (int)v;
}
/* A tag at `at` of `buf` (up to `end`): its code, body and the next tag. */
static int swf_tag(const uint8_t *buf,size_t at,size_t end,unsigned *code,size_t *body,size_t *len,size_t *next) {
    if (at+2>end) return 0;
    unsigned v=buf[at] | buf[at+1]<<8;
    *code=v>>6; *len=v&0x3f; *body=at+2;
    if (*len==0x3f) {
        if (at+6>end) return 0;
        *len=buf[at+2] | buf[at+3]<<8 | buf[at+4]<<16 | (size_t)buf[at+5]<<24;
        *body=at+6;
    }
    *next=*body+*len;
    return *next<=end;
}
/* The depth field of a placing or removing tag in a sprite, or NULL. */
static uint8_t *swf_depth(uint8_t *buf,unsigned code,size_t body,size_t len) {
    if ((code==26 || code==28) && len>=(code==26 ? 3u : 2u)) return buf+body+(code==26 ? 1 : 0);
    if (code==70 && len>=4) return buf+body+2;
    if (code==5 && len>=4) return buf+body+2;
    return NULL;
}
/* PlaceObject2/3's instance name ("Item_3_0"), or NULL. */
static const char *swf_place_name(const uint8_t *t,unsigned code,size_t len) {
    size_t p=code==70 ? 2 : 1;
    unsigned flags=t[0], flags2=code==70 ? t[1] : 0;
    p+=2;                                        /* depth */
    if (code==70 && (flags2&0x08)) { while (p<len && t[p]) ++p; ++p; } /* class name */
    if (flags&0x02) p+=2;                        /* character id */
    if (!(flags&0x20) || p>=len) return NULL;
    Bits b={t,p*8};
    if (flags&0x04) {                            /* matrix */
        if (bits_read(&b,1)) { int n=bits_read(&b,5); bits_read(&b,n); bits_read(&b,n); }
        if (bits_read(&b,1)) { int n=bits_read(&b,5); bits_read(&b,n); bits_read(&b,n); }
        int n=bits_read(&b,5); bits_read(&b,n); bits_read(&b,n);
        p=(b.bit+7)/8;
    }
    if (flags&0x08) {                            /* color transform with alpha */
        b.bit=p*8;
        int add=bits_read(&b,1), mult=bits_read(&b,1), n=bits_read(&b,4);
        if (mult) for (int i=0;i<4;++i) bits_read(&b,n);
        if (add) for (int i=0;i<4;++i) bits_read(&b,n);
        p=(b.bit+7)/8;
    }
    if (flags&0x10) p+=2;                        /* ratio */
    if (p>=len || !memchr(t+p,0,len-p)) return NULL;
    return (const char *)t+p;
}
/* PlaceObject2's 2D translation in twips when HasCharacter|HasMatrix (0x06) is set. */
static int swf_place_translate(const uint8_t *t,unsigned code,size_t len,int *tx,int *ty) {
    if (code!=26 || len<6 || (t[0]&0x06)!=0x06) return 0;
    Bits b={t,5*8};
    if (bits_read(&b,1)) { int n=(int)bits_read(&b,5); bits_read(&b,n); bits_read(&b,n); }
    if (bits_read(&b,1)) { int n=(int)bits_read(&b,5); bits_read(&b,n); bits_read(&b,n); }
    int n=(int)bits_read(&b,5);
    *tx=bits_read_signed(&b,n);
    *ty=bits_read_signed(&b,n);
    return (b.bit+7)/8 <= len;
}
/* Encodes a pure-translation SWF MATRIX with 15-bit signed twips (40 bits = 5 bytes). */
static void pack_matrix15(uint8_t out[5],int tx,int ty) {
    const uint64_t v=((uint64_t)15<<33) |
                     ((uint64_t)((unsigned)tx&0x7fffu)<<18) |
                     ((uint64_t)((unsigned)ty&0x7fffu)<<3);
    out[0]=(uint8_t)(v>>32);
    out[1]=(uint8_t)(v>>24);
    out[2]=(uint8_t)(v>>16);
    out[3]=(uint8_t)(v>>8);
    out[4]=(uint8_t)v;
}
int runtime_patch_optionsetting_gfx(const uint8_t *src,size_t size,uint8_t **out_buf,size_t *out_size);
int runtime_generate_lamp_list_gfx(const uint8_t *src,size_t size,int rows,uint8_t **out_buf,size_t *out_size);
/* Appends 6th & 7th row slots (`Item_5_0`, `Item_6_0`) to `Top.CommandList` in `title*.gfx`
 * so all 7 online Title Menu items (`Continue`, `Load Game`, `New Game`, `Multiplayer`,
 * `System`, `Switch to Offline`, `Exit Game`) render simultaneously without scrolling
 * (obsolete PS4 PSN `Information` item is omitted in `bbport_game_menu.cpp`). */
static int fix_title_layout(const uint8_t *src,size_t size,uint8_t **out_buf,size_t *out_size) {
    if (size<16 || memcmp(src,"GFX",3)) return 0;
    const size_t rect=(5+4*(src[8]>>3)+7)/8, first=8+rect+4;
    unsigned code; size_t body,len,next;
    long cmd_sprite=-1;
    for (size_t at=first; swf_tag(src,at,size,&code,&body,&len,&next) && code; at=next) {
        if (code!=39 || len<4) continue;
        size_t inner,ilen,inext; unsigned c;
        for (size_t t=body+4; swf_tag(src,t,next,&c,&inner,&ilen,&inext) && c; t=inext) {
            if ((c==26 || c==70) && ilen>=5 && (src[inner]&0x02) && !(c==70 && (src[inner+1]&0x08))) {
                const char *name=swf_place_name(src+inner,c,ilen);
                const size_t cid_off=(c==70 ? 4u : 3u);
                if (name && !strcmp(name,"CommandList") && cid_off+2<=ilen)
                    cmd_sprite=src[inner+cid_off] | (src[inner+cid_off+1]<<8);
            }
        }
    }
    if (cmd_sprite<0) return 0;
    for (size_t at=first; swf_tag(src,at,size,&code,&body,&len,&next) && code; at=next) {
        if (code!=39 || len<4 || (src[body] | src[body+1]<<8)!=cmd_sprite) continue;
        int found[5]={0}, tx[5]={0}, ty[5]={0};
        unsigned depth[5]={0}, item_cid=0;
        size_t inner,ilen,inext; unsigned c;
        for (size_t t=body+4; swf_tag(src,t,next,&c,&inner,&ilen,&inext) && c && c!=1; t=inext) {
            if (c!=26 && c!=70) continue;
            const char *name=swf_place_name(src+inner,c,ilen);
            if (!name) continue;
            if (!strcmp(name,"Item_5_0") || !strcmp(name,"Item_6_0")) return 0;
            if (!strncmp(name,"Item_",5) && name[5]>='0' && name[5]<='4' && !strcmp(name+6,"_0")) {
                const int idx=name[5]-'0';
                if (c!=26 || ilen<6 || (src[inner]&0x06)!=0x06) return 0;
                if (!swf_place_translate(src+inner,c,ilen,&tx[idx],&ty[idx])) return 0;
                const unsigned cid=(unsigned)src[inner+3] | ((unsigned)src[inner+4]<<8);
                if (item_cid && cid!=item_cid) return 0;
                item_cid=cid;
                depth[idx]=(unsigned)src[inner+1] | ((unsigned)src[inner+2]<<8);
                found[idx]=1;
            }
        }
        for (int i=0;i<5;++i) if (!found[i] || !depth[i]) return 0;
        const int step_y=ty[4]-ty[3];
        const int ty5=ty[4]+step_y;
        const int ty6=ty[4]+2*step_y;
        if (tx[4]!=tx[3] || step_y<=0 || depth[3]<=depth[4]) return 0;
        if (tx[4]<-16384 || tx[4]>16383 || ty6<-16384 || ty6>16383) return 0;
        const unsigned depth_step=depth[3]-depth[4];
        const unsigned depth_shift=2*depth_step;
        const unsigned depth5=depth[4]+depth_step;
        uint8_t item6[25]={
            0xbf, 0x06, 19, 0, 0, 0,
            0x26,
            (uint8_t)(depth[4]&0xff), (uint8_t)(depth[4]>>8),
            (uint8_t)(item_cid&0xff), (uint8_t)(item_cid>>8),
            0, 0, 0, 0, 0,
            'I','t','e','m','_','6','_','0',0
        };
        uint8_t item5[25]={
            0xbf, 0x06, 19, 0, 0, 0,
            0x26,
            (uint8_t)(depth5&0xff), (uint8_t)(depth5>>8),
            (uint8_t)(item_cid&0xff), (uint8_t)(item_cid>>8),
            0, 0, 0, 0, 0,
            'I','t','e','m','_','5','_','0',0
        };
        pack_matrix15(item6+11,tx[4],ty6);
        pack_matrix15(item5+11,tx[4],ty5);

        const size_t orig_hdr=body-at;
        const size_t added_bytes=sizeof(item6)+sizeof(item5);
        const size_t new_sprite_len=len+added_bytes;
        const size_t new_total=size-orig_hdr+6+added_bytes;
        uint8_t *dst=malloc(new_total);
        if (!dst) return 0;
        size_t wp=0;
        memcpy(dst+wp,src,at); wp+=at;
        dst[wp++]=0xff; dst[wp++]=0x09; /* DefineSprite (code=39) long header */
        dst[wp++]=(uint8_t)(new_sprite_len&0xff);
        dst[wp++]=(uint8_t)((new_sprite_len>>8)&0xff);
        dst[wp++]=(uint8_t)((new_sprite_len>>16)&0xff);
        dst[wp++]=(uint8_t)((new_sprite_len>>24)&0xff);
        memcpy(dst+wp,src+body,4); wp+=4;
        memcpy(dst+wp,item6,sizeof(item6)); wp+=sizeof(item6);
        memcpy(dst+wp,item5,sizeof(item5)); wp+=sizeof(item5);
        const size_t existing_start=wp;
        const size_t existing_len=len-4;
        memcpy(dst+wp,src+body+4,existing_len); wp+=existing_len;
        for (size_t t=existing_start; swf_tag(dst,t,existing_start+existing_len,&c,&inner,&ilen,&inext) && c; t=inext) {
            uint8_t *d=swf_depth(dst,c,inner,ilen);
            if (!d) continue;
            const unsigned v=(unsigned)d[0] | ((unsigned)d[1]<<8);
            if (v+depth_shift>0xffffu) { free(dst); return 0; }
            const unsigned nv=v+depth_shift;
            d[0]=(uint8_t)(nv&0xff);
            d[1]=(uint8_t)(nv>>8);
        }
        memcpy(dst+wp,src+next,size-next); wp+=size-next;
        dst[4]=(uint8_t)(new_total&0xff);
        dst[5]=(uint8_t)((new_total>>8)&0xff);
        dst[6]=(uint8_t)((new_total>>16)&0xff);
        dst[7]=(uint8_t)((new_total>>24)&0xff);
        *out_buf=dst;
        *out_size=new_total;
        return 1;
    }
    return 0;
}
static int has_suffix_nocase(const char *s,size_t n,const char *suf) {
    const size_t k=strlen(suf);
    return n>=k && !strcasecmp(s+n-k,suf);
}
/* Virtual dynamic-height Lamp CommandList layouts: `/menu/bblamplist<1..9>.gfx` synthesized
 * in-memory from the real `/menu/commandlist.gfx` (zero files written to dvdroot_ps4). */
static int lamp_list_virtual_rows(const char *guest) {
    if (!guest) return 0;
    const size_t n=strlen(guest);
    /* Match suffix "/menu/bblamplistX.gfx" (21 bytes) case-insensitively. */
    if (n<21) return 0;
    const char *p=guest+n-21;
    if (strncasecmp(p,"/menu/bblamplist",16)!=0) return 0;
    if (p[16]<'1' || p[16]>'9') return 0;
    if (strcasecmp(p+17,".gfx")!=0) return 0;
    return p[16]-'0';
}
static int lamp_list_base_path(const char *guest,char *out,size_t size) {
    const size_t n=strlen(guest);
    if (n<21) return ENOENT;
    char base_guest[1024];
    const size_t prefix=n-15; /* keeps ".../menu/" */
    if (prefix+16>=sizeof(base_guest)) return ENAMETOOLONG;
    memcpy(base_guest,guest,prefix);
    memcpy(base_guest+prefix,"commandlist.gfx",16);
    const int e=translate(base_guest,out,size);
    if (e) return e;
    if (access(out,F_OK)!=0 && !fix_case(out)) return ENOENT;
    return runtime_remote_fetch(out);
}
typedef struct { uint8_t *data; size_t size; } LampGfxCache;
static LampGfxCache lamp_gfx_cache[10];
static pthread_mutex_t lamp_gfx_lock=PTHREAD_MUTEX_INITIALIZER;
static int get_lamp_list_gfx(const char *guest,int rows,const uint8_t **out_data,size_t *out_size) {
    if (rows<1 || rows>9) return 0;
    pthread_mutex_lock(&lamp_gfx_lock);
    if (lamp_gfx_cache[rows].data) {
        *out_data=lamp_gfx_cache[rows].data;
        *out_size=lamp_gfx_cache[rows].size;
        pthread_mutex_unlock(&lamp_gfx_lock);
        return 1;
    }
    char host_path[1024];
    if (lamp_list_base_path(guest,host_path,sizeof(host_path))!=0) {
        pthread_mutex_unlock(&lamp_gfx_lock);
        return 0;
    }
    int fd=open(host_path,O_RDONLY);
    if (fd<0) { pthread_mutex_unlock(&lamp_gfx_lock); return 0; }
    struct stat s;
    if (fstat(fd,&s) || s.st_size<=0 || s.st_size>(4<<20)) {
        close(fd); pthread_mutex_unlock(&lamp_gfx_lock); return 0;
    }
    uint8_t *src=malloc((size_t)s.st_size);
    if (!src || pread(fd,src,(size_t)s.st_size,0)!=s.st_size) {
        free(src); close(fd); pthread_mutex_unlock(&lamp_gfx_lock); return 0;
    }
    close(fd);
    uint8_t *gen=NULL; size_t gen_sz=0;
    const int ok=runtime_generate_lamp_list_gfx(src,(size_t)s.st_size,rows,&gen,&gen_sz);
    free(src);
    if (!ok || !gen || !gen_sz) {
        free(gen); pthread_mutex_unlock(&lamp_gfx_lock); return 0;
    }
    lamp_gfx_cache[rows].data=gen;
    lamp_gfx_cache[rows].size=gen_sz;
    *out_data=gen;
    *out_size=gen_sz;
    pthread_mutex_unlock(&lamp_gfx_lock);
    return 1;
}
static int open_lamp_list_memfd(const char *guest,int rows) {
    const uint8_t *buf=NULL; size_t sz=0;
    if (!get_lamp_list_gfx(guest,rows,&buf,&sz)) return -1;
    int mfd=memfd_create("bblamplist.gfx",MFD_CLOEXEC);
    if (mfd<0 || write(mfd,buf,sz)!=(ssize_t)sz || lseek(mfd,0,SEEK_SET)) {
        if (mfd>=0) close(mfd);
        return -1;
    }
    return mfd;
}
/* The host file for `guest`: a fixed copy (a memfd) for the option/title layouts, else `host`. */
static int menu_layout_file(const char *guest,int host) {
    const size_t n=strlen(guest);
    if (n < 15 || (guest[n-1] != 'x' && guest[n-1] != 'X')) return host;
    const int is_option=has_suffix_nocase(guest,n,"/menu/optionsetting.gfx");
    const int is_title=!is_option && (has_suffix_nocase(guest,n,"/menu/title.gfx") ||
                                      has_suffix_nocase(guest,n,"/menu/title_dlc.gfx") ||
                                      has_suffix_nocase(guest,n,"/menu/title_dlc_eu.gfx"));
    if (!is_option && !is_title) return host;
    static int menu_off = -1;
    if (menu_off < 0) menu_off = bb_env_off("BB_GAME_MENU") ? 1 : 0;
    if (menu_off) return host;
    struct stat s;
    if (fstat(host,&s) || s.st_size<=0 || s.st_size>(16<<20)) return host;
    uint8_t *buf=malloc((size_t)s.st_size);
    if (!buf) return host;
    if (pread(host,buf,(size_t)s.st_size,0)!=s.st_size) { free(buf); return host; }
    uint8_t *write_buf=buf;
    size_t write_size=(size_t)s.st_size;
    uint8_t *patched=NULL;
    size_t patched_size=0;
    if (is_option) {
        if (!runtime_patch_optionsetting_gfx(buf,write_size,&patched,&patched_size)) { free(buf); return host; }
    } else {
        if (!fix_title_layout(buf,write_size,&patched,&patched_size)) { free(buf); return host; }
    }
    free(buf);
    buf=patched;
    write_buf=patched;
    write_size=patched_size;
    int fixed=memfd_create(is_option ? "optionsetting.gfx" : "title.gfx",MFD_CLOEXEC);
    if (fixed<0 || write(fixed,write_buf,write_size)!=(ssize_t)write_size || lseek(fixed,0,SEEK_SET)) {
        if (fixed>=0) close(fixed);
        free(buf); return host;
    }
    free(buf);
    close(host);
    if (is_option) {
        static int told_opt;
        if (!__atomic_exchange_n(&told_opt,1,__ATOMIC_RELAXED))
            printf("Runtime: %s: expanded System (9 rows) & Controls/KeyBindings/Display/Effects (11 rows + gothic ScrollBarV) to [32..1048]\n",guest);
    } else {
        static int told_title;
        if (!__atomic_exchange_n(&told_title,1,__ATOMIC_RELAXED))
            printf("Runtime: %s: expanded CommandList to 7 row slots (Multiplayer + Online/Offline Switch + Exit Game)\n",guest);
    }
    return fixed;
}
/* All operations return >=0 or -(host errno); wrappers adapt the convention. */
/* The host file a guest path opens (mods and case included), for the GPU side reading the game's
 * own files (gpu/: button prompt icons). 0 or a host errno. */
int runtime_file_host_path(const char *guest,char *out,size_t size) {
    const int e=translate(guest,out,size);
    if (e) return e;
    if (access(out,F_OK)!=0 && !fix_case(out)) return ENOENT;
    return runtime_remote_fetch(out);
}
static int64_t do_open(const char *guest,int flags,int mode) {
    if (guest) bbcoop_file_opened(guest);
    if (game_path(guest) && (flags & (3|0x8|0x200|0x400|0x800))) return -EROFS;
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    char *commit=NULL, *temp=NULL, current[1024];
    snprintf(current,sizeof(current),"%s",path);
    if (save_path(guest)) current_copy(current,sizeof(current),0);
    int host;
    const int lamp_rows=(!(flags&3) && game_path(guest)) ? lamp_list_virtual_rows(guest) : 0;
    if (lamp_rows>0) {
        host=open_lamp_list_memfd(guest,lamp_rows);
        if (host<0) errno=ENOENT;
    } else if (save_path(guest) && (flags&3)) {
        host=open_for_commit(path,current,flags,mode,&commit,&temp);
        if (host<0) { errno=-host; host=-1; }
    } else {
        if (game_path(guest) && (e=runtime_remote_fetch(current))) return -e;
#ifdef _WIN32
        const int use_ahead = game_path(guest) && !(flags & (3|0x8|0x200|0x400|0x800|0x20000));
        host = use_ahead ? bb_open_ahead(current, host_flags(flags), mode ? mode : 0644)
                         : open(current, host_flags(flags), mode ? mode : 0644);
        if (host<0 && errno==ENOENT && !(flags&0x200) && !save_path(guest) && fix_case(current)) {
            if (game_path(guest) && (e=runtime_remote_fetch(current))) return -e;
            host = use_ahead ? bb_open_ahead(current, host_flags(flags), mode ? mode : 0644)
                             : open(current, host_flags(flags), mode ? mode : 0644);
            snprintf(path,sizeof(path),"%s",current); // the directory listing below uses it
        }
#else
        host=open(current,host_flags(flags),mode ? mode : 0644);
        if (host<0 && errno==ENOENT && !(flags&0x200) && !save_path(guest) && fix_case(current)) {
            if (game_path(guest) && (e=runtime_remote_fetch(current))) return -e;
            host=open(current,host_flags(flags),mode ? mode : 0644);
            snprintf(path,sizeof(path),"%s",current); // the directory listing below uses it
        }
#endif
    }
    if (host>=0 && (flags&0x200)) invalidate_case_cache();
    if (host>=0 && !lamp_rows && !(flags&3) && game_path(guest)) host=menu_layout_file(guest,host);
    if (host>=0 && save_path(guest)) note_save_slot(path);
    if (save_trace() && save_path(guest))
        printf("Save trace: open(%s, flags 0x%x) -> host %d%s%s\n",guest,flags,host,temp ? ", copy " : "",temp ? temp : "");
    if (host<0) {
        e=errno;
        if (e==ENOENT) {
            ++missing;
            static int log_missing = -1;
            if (log_missing < 0) {
                log_missing = (bb_env_on("BB_FILE_TRACE") || bb_env_on("BB_VERBOSE_RUNTIME")) ? 1 : 0;
            }
            if (log_missing) printf("Runtime: open(%s) -> not found\n",guest);
        }
        return -e;
    }
    struct stat s;
    Listing *dir=NULL;
    if (!fstat(host,&s) && S_ISDIR(s.st_mode)) dir=list_directory(path);
#if defined(__linux__) && defined(POSIX_FADV_WILLNEED)
    if (!dir && !(flags&3) && game_path(guest) && !lamp_rows &&
        s.st_size>0 && s.st_size<=(64LL<<20)) {
        static int open_ahead_linux=-1;
        int oa=__atomic_load_n(&open_ahead_linux,__ATOMIC_RELAXED);
        if (oa<0) {
            oa=bb_env_off("BB_OPEN_AHEAD") ? 0 : 1;
            __atomic_store_n(&open_ahead_linux,oa,__ATOMIC_RELAXED);
        }
        if (oa) (void)posix_fadvise(host,0,0,POSIX_FADV_WILLNEED);
    }
#endif
    pthread_mutex_lock(&lock);
    int fd=-1;
    for (int i=3;i<MAX_FILES;++i) if (!files[i].used) { fd=i; break; }
    if (fd<0) {
        pthread_mutex_unlock(&lock); close(host); free_listing(dir);
        if (temp) unlink(temp);
        free(commit); free(temp); return -EMFILE;
    }
    files[fd]=(File){.used=1,.host=host,.dir=dir,.commit=commit,.temp=temp};
    snprintf(files[fd].path,sizeof(files[fd].path),"%s",guest);
    ++opens;
    pthread_mutex_unlock(&lock);
    if (!dir && is_interesting_asset_path(guest)) {
        runtime_flight_record(save_path(guest) ? (temp ? "SAVE_WR" : "SAVE_RD") : "FILE_OPEN", guest);
    }
    if (audio_trace() && strstr(guest,"sound/")) printf("Audio trace: open(%s) -> fd %d, %lld bytes\n",guest,fd,(long long)s.st_size);
    static int mod_trace_cached = -1;
    static const char *mod_root_cached = NULL;
    if (mod_trace_cached < 0) {
        const char *mt = bb_env("BB_MOD_TRACE");
        mod_root_cached = bb_env("BB_MODS_DIR");
        mod_trace_cached = (mt && mt[0] == '1' && mod_root_cached) ? 1 : 0;
    }
    if (mod_trace_cached) {
        char actual[PATH_MAX],root[PATH_MAX];
        static unsigned traced;
        if (realpath(path,actual) && realpath(mod_root_cached,root)) {
            size_t n=strlen(root);
            if (!strncmp(actual,root,n) && actual[n]=='/' &&
                __atomic_fetch_add(&traced,1,__ATOMIC_RELAXED)<32)
                printf("Mods: open %s -> %s\n",guest,actual);
        }
    }
    if (save_trace() && save_path(guest)) printf("Save trace: open(%s) -> fd %d\n",guest,fd);
    return fd;
}
static int64_t do_close(int fd) {
    if (fd>=0 && fd<3) return 0;
    pthread_mutex_lock(&lock);
    File *f=get(fd);
    if (!f) { pthread_mutex_unlock(&lock); return -EBADF; }
    File closed=*f;
    *f=(File){0};
    pthread_mutex_unlock(&lock);
    free_listing(closed.dir);
    int result=0;
    if (closed.temp) result=commit_file(&closed);
    else close(closed.host);
    if (save_trace() && save_path(closed.path))
        printf("Save trace: close(fd %d, %s)%s -> %d\n",fd,closed.path,closed.temp ? closed.dirty ? " commit" : " unwritten" : "",result);
    free(closed.commit); free(closed.temp);
    return result;
}
static int host_fd(int fd) {
    if (fd>=0 && fd<3) return fd;
    File *f=get(fd);
    return f ? f->host : -1;
}
static int host_fd_written(int fd) {
    if (fd>=0 && fd<3) return fd;
    File *f=get(fd);
    if (!f) return -1;
    if (!f->dirty && save_trace() && save_path(f->path)) printf("Save trace: first write to fd %d (%s)\n",fd,f->path);
    f->dirty=1;
    return f->host;
}
/* The GPU side is told of the write first (runtime_memory_note_write: its tracking unprotects the
 * range). Pages protected again meanwhile would make the kernel's copy fail with EFAULT instead
 * of faulting to our handler: a user-mode write to each page first goes through the handler. */
static void touch_for_write(void *buffer,uint64_t size) {
    if (!size || (uintptr_t)buffer + size <= UINT64_C(0x1000000000)) return;
    uintptr_t p=(uintptr_t)buffer & ~(uintptr_t)4095, end=(uintptr_t)buffer+size;
    for (; p<end; p+=4096) {
        volatile unsigned char *b=(volatile unsigned char *)(p<(uintptr_t)buffer ? (uintptr_t)buffer : p);
        *b=*b;
    }
}
/* A page protected again between the touch and the kernel's copy (the GPU side re-arms its write
 * traps): EFAULT with nothing read. Touched again, the read is tried again a few times. */
static ssize_t read_retrying(int h,void *buffer,uint64_t size,int64_t offset,int positional) {
    ssize_t n=-1;
    for (int attempt=0; attempt<8; ++attempt) {
#ifdef _WIN32
        n=positional ? pread(h,buffer,size,offset) : bb_read(h,buffer,size);
#else
        n=positional ? pread(h,buffer,size,offset) : read(h,buffer,size);
#endif
        if (n>=0 || errno!=EFAULT) break;
        touch_for_write(buffer,size);
    }
    return n;
}
static int64_t do_read(int fd,void *buffer,uint64_t size) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    runtime_memory_note_write((uintptr_t)buffer,size);
    /* Write traps over the buffer lifted at once (one call), not page by page through the fault
     * handler: a level's files streaming in made 12-15 thousand faults a second (Windows: hitches
     * of 60-200 ms, its exceptions cost more). */
    runtime_memory_prepare_cpu_write((uintptr_t)buffer,size);
    touch_for_write(buffer,size);
    ssize_t n=read_retrying(h,buffer,size,0,0);
    if (n<0) { if (audio_trace()) printf("Audio trace: read(fd %d, %llu) failed, errno %d\n",fd,(unsigned long long)size,errno); return -errno; }
    if (n>0) runtime_memory_note_write((uintptr_t)buffer,(uint64_t)n); /* and once the data is there */
    if (n>0) runtime_memory_note_cpu_write((uintptr_t)buffer,(uint64_t)n);
    __atomic_add_fetch(&reads,1,__ATOMIC_RELAXED); __atomic_add_fetch(&bytes_read,(uint64_t)n,__ATOMIC_RELAXED);
    return n;
}
static int64_t do_pread(int fd,void *buffer,uint64_t size,int64_t offset) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    runtime_memory_note_write((uintptr_t)buffer,size);
    /* Write traps over the buffer lifted at once (one call), not page by page through the fault
     * handler: a level's files streaming in made 12-15 thousand faults a second (Windows: hitches
     * of 60-200 ms, its exceptions cost more). */
    runtime_memory_prepare_cpu_write((uintptr_t)buffer,size);
    touch_for_write(buffer,size);
    ssize_t n=read_retrying(h,buffer,size,offset,1);
    if (n<0) { if (audio_trace()) printf("Audio trace: pread(fd %d, %llu @%lld) failed, errno %d\n",fd,(unsigned long long)size,(long long)offset,errno); return -errno; }
    if (n>0) runtime_memory_note_write((uintptr_t)buffer,(uint64_t)n); /* and once the data is there */
    if (n>0) runtime_memory_note_cpu_write((uintptr_t)buffer,(uint64_t)n);
    __atomic_add_fetch(&reads,1,__ATOMIC_RELAXED); __atomic_add_fetch(&bytes_read,(uint64_t)n,__ATOMIC_RELAXED);
    return n;
}
/* Pages the GPU side keeps without access (data newer in VRAM, runtime_memory_trap reasons from
 * 16 up) would make the kernel's copy fail with EFAULT: a user-mode read of each page first goes
 * through the handler, which copies the data back. */
static void touch_for_read(const void *buffer,uint64_t size) {
    if (!size) return;
    uintptr_t p=(uintptr_t)buffer & ~(uintptr_t)4095, end=(uintptr_t)buffer+size;
    for (; p<end; p+=4096)
        (void)*(volatile const unsigned char *)(p<(uintptr_t)buffer ? (uintptr_t)buffer : p);
}
static int64_t do_write(int fd,const void *buffer,uint64_t size) {
    int h=host_fd_written(fd);
    if (h<0) return -EBADF;
    touch_for_read(buffer,size);
    ssize_t n=write(h,buffer,size);
    if (n<0) return -errno;
    __atomic_add_fetch(&writes,1,__ATOMIC_RELAXED);
    return n;
}
static int64_t do_pwrite(int fd,const void *buffer,uint64_t size,int64_t offset) {
    int h=host_fd_written(fd);
    if (h<0) return -EBADF;
    touch_for_read(buffer,size);
    ssize_t n=pwrite(h,buffer,size,offset);
    return n<0 ? -errno : n;
}
static int64_t do_lseek(int fd,int64_t offset,int whence) {
    if (save_trace()) { File *t=get(fd); if (t && save_path(t->path)) printf("Save trace: lseek(fd %d, %lld, %d)\n",fd,(long long)offset,whence); }
    File *f=get(fd);
    if (!f) return -EBADF;
    if (whence<0 || whence>2) return -EINVAL;
    if (f->dir) {
        /* Directory offsets are entry indices for getdirentries. */
        if (whence==0 && offset>=0) { f->position=(size_t)offset; return offset; }
        return -EINVAL;
    }
#ifdef _WIN32
    int64_t r=bb_lseek(f->host,offset,whence);
#else
    off_t r=lseek(f->host,offset,whence);
#endif
    return r<0 ? -errno : r;
}
static int64_t do_fstat(int fd,GuestStat *out) {
    if (save_trace()) { File *t=get(fd); if (t && save_path(t->path)) printf("Save trace: fstat(fd %d)\n",fd); }
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    if (!out) return -EFAULT;
    struct stat s;
    if (fstat(h,&s)) return -errno;
    convert_stat(&s,out); return 0;
}
static int64_t do_stat(const char *guest,GuestStat *out) {
    char path[1024]; struct stat s;
    if (!out) return -EFAULT;
    const int lamp_rows=game_path(guest) ? lamp_list_virtual_rows(guest) : 0;
    if (lamp_rows>0) {
        const uint8_t *buf=NULL; size_t sz=0;
        if (lamp_list_base_path(guest,path,sizeof(path))!=0 || stat(path,&s)!=0 ||
            !get_lamp_list_gfx(guest,lamp_rows,&buf,&sz)) return -ENOENT;
        convert_stat(&s,out);
        out->size=(int64_t)sz;
        return 0;
    }
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    if (save_path(guest)) current_copy(path,sizeof(path),0);
    int r=stat(path,&s) ? -errno : 0;
    if (r==-ENOENT && !save_path(guest) && fix_case(path)) r=stat(path,&s) ? -errno : 0;
    if (save_trace() && save_path(guest)) printf("Save trace: stat(%s) -> %d, %lld bytes\n",guest,r,r ? -1LL : (long long)s.st_size);
    if (r) return r;
    convert_stat(&s,out);
    int64_t size;
    if (game_path(guest) && runtime_remote_size(path,&size)) out->size=size; /* not fetched yet */
    return 0;
}
static int64_t do_getdents(int fd,char *buffer,uint64_t size,int64_t *basep) {
    pthread_mutex_lock(&lock);
    File *f=get(fd);
    int64_t result=0;
    if (!f) result=-EBADF;
    else if (!f->dir) result=-EINVAL;
    else if (!buffer) result=-EFAULT;
    else if (size<512) result=-EINVAL;
    else {
        if (basep) *basep=(int64_t)f->position;
        uint64_t written=0;
        while (f->position<f->dir->count) {
            const char *name=f->dir->names+f->dir->offsets[f->position];
            size_t n=strlen(name); if (n>255) n=255;
            uint16_t reclen=(uint16_t)((8+n+1+7)&~(size_t)7);
            if (written+reclen>size) break;
            char *p=buffer+written;
            memset(p,0,reclen);
            uint32_t ino=(uint32_t)f->position+1;
            memcpy(p,&ino,4); memcpy(p+4,&reclen,2);
            p[6]=(char)f->dir->types[f->position]; p[7]=(char)n;
            memcpy(p+8,name,n);
            written+=reclen; ++f->position;
        }
        result=(int64_t)written;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static int64_t path_op(const char *guest,int op,int mode) {
    if (game_path(guest)) return -EROFS;
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    int r= op==0 ? mkdir(path,mode ? mode : 0755) : op==1 ? rmdir(path) : unlink(path);
    if (!r) invalidate_case_cache();
    r=r ? -errno : 0;
    if (save_trace() && save_path(guest)) printf("Save trace: %s(%s) -> %d\n",op==0 ? "mkdir" : op==1 ? "rmdir" : "unlink",guest,r);
    return r;
}
static int64_t do_rename(const char *from,const char *to) {
    if (game_path(from) || game_path(to)) return -EROFS;
    char a[1024],b[1024];
    int e=translate(from,a,sizeof(a));
    if (!e) e=translate(to,b,sizeof(b));
    if (e) return -e;
    int r=rename(a,b) ? -errno : 0;
    if (!r) invalidate_case_cache();
    if (save_trace() && (save_path(from) || save_path(to))) printf("Save trace: rename(%s, %s) -> %d\n",from,to,r);
    return r;
}
static int64_t do_ftruncate(int fd,int64_t length) {
    int h=host_fd_written(fd);
    if (h<0) return -EBADF;
    return ftruncate(h,length) ? -errno : 0;
}
static int64_t do_truncate(const char *guest,int64_t length) {
    if (game_path(guest)) return -EROFS;
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    if (save_path(guest)) current_copy(path,sizeof(path),1);
    if (save_trace() && save_path(guest)) printf("Save trace: truncate(%s, %lld)\n",guest,(long long)length);
    return truncate(path,length) ? -errno : 0;
}
static int64_t do_fsync(int fd) {
    if (fast_load_enabled() && fd>=3) {
        File *f=get(fd);
        if (f && f->commit) return 0; /* staged .bbtmp save file: synced asynchronously on close */
    }
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    return fsync(h) ? -errno : 0;
}
static int64_t do_access(const char *guest,int mode) {
    char path[1024];
    if (game_path(guest) && lamp_list_virtual_rows(guest)>0) {
        return lamp_list_base_path(guest,path,sizeof(path))==0 ? 0 : -ENOENT;
    }
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    if (save_path(guest)) current_copy(path,sizeof(path),0);
    int r=access(path,mode&7) ? -errno : 0;
    if (r==-ENOENT && !save_path(guest) && fix_case(path)) r=access(path,mode&7) ? -errno : 0;
    return r;
}

/* Convention adapters: sceKernel* -> Orbis error codes, POSIX -> -1 + errno. */
static int64_t sce(int64_t r) { return r<0 ? ERR(runtime_guest_errno((int)-r)) : r; }
static int64_t posix(int64_t r) { if (r<0) { *runtime_errno()=runtime_guest_errno((int)-r); return -1; } return r; }
#define PAIR(name,params,args) \
    static ABI int64_t sce_##name params { return sce(do_##name args); } \
    static ABI int64_t posix_##name params { return posix(do_##name args); }
PAIR(open,(const char *p,int f,int m),(p,f,m))
PAIR(close,(int fd),(fd))
PAIR(read,(int fd,void *b,uint64_t n),(fd,b,n))
PAIR(pread,(int fd,void *b,uint64_t n,int64_t o),(fd,b,n,o))
PAIR(write,(int fd,const void *b,uint64_t n),(fd,b,n))
PAIR(pwrite,(int fd,const void *b,uint64_t n,int64_t o),(fd,b,n,o))
PAIR(lseek,(int fd,int64_t o,int w),(fd,o,w))
PAIR(fstat,(int fd,GuestStat *s),(fd,s))
PAIR(stat,(const char *p,GuestStat *s),(p,s))
PAIR(getdents,(int fd,char *b,uint64_t n,int64_t *base),(fd,b,n,base))
PAIR(rename,(const char *a,const char *b),(a,b))
PAIR(ftruncate,(int fd,int64_t l),(fd,l))
PAIR(truncate,(const char *p,int64_t l),(p,l))
PAIR(fsync,(int fd),(fd))
static ABI int64_t posix_access(const char *p,int m) { return posix(do_access(p,m)); }
static ABI int64_t sce_mkdir(const char *p,int m) { return sce(path_op(p,0,m)); }
static ABI int64_t posix_mkdir(const char *p,int m) { return posix(path_op(p,0,m)); }
static ABI int64_t sce_rmdir(const char *p) { return sce(path_op(p,1,0)); }
static ABI int64_t posix_rmdir(const char *p) { return posix(path_op(p,1,0)); }
static ABI int64_t sce_unlink(const char *p) { return sce(path_op(p,2,0)); }
static ABI int64_t posix_unlink(const char *p) { return posix(path_op(p,2,0)); }
static ABI int32_t sce_check_reachability(const char *p) {
    GuestStat s; return (int32_t)sce(do_stat(p,&s));
}

static const RuntimeExport exports[]={
    {"sceKernelOpen",sce_open}, {"open",posix_open}, {"_open",posix_open},
    {"sceKernelClose",sce_close}, {"close",posix_close}, {"_close",posix_close},
    {"sceKernelRead",sce_read}, {"read",posix_read}, {"_read",posix_read},
    {"sceKernelPread",sce_pread}, {"pread",posix_pread},
    {"sceKernelWrite",sce_write}, {"write",posix_write}, {"_write",posix_write},
    {"sceKernelPwrite",sce_pwrite}, {"pwrite",posix_pwrite},
    {"sceKernelLseek",sce_lseek}, {"lseek",posix_lseek},
    {"sceKernelFstat",sce_fstat}, {"fstat",posix_fstat},
    {"sceKernelStat",sce_stat}, {"stat",posix_stat},
    {"sceKernelGetdirentries",sce_getdents}, {"getdirentries",posix_getdents},
    {"sceKernelRename",sce_rename}, {"rename",posix_rename},
    {"sceKernelFtruncate",sce_ftruncate}, {"ftruncate",posix_ftruncate},
    {"sceKernelTruncate",sce_truncate}, {"truncate",posix_truncate},
    {"sceKernelFsync",sce_fsync}, {"fsync",posix_fsync},
    {"access",posix_access}, {"sceKernelCheckReachability",sce_check_reachability},
    {"sceKernelMkdir",sce_mkdir}, {"mkdir",posix_mkdir},
    {"sceKernelRmdir",sce_rmdir}, {"rmdir",posix_rmdir},
    {"sceKernelUnlink",sce_unlink}, {"unlink",posix_unlink},
};
uintptr_t runtime_file_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
/* Host-side helpers for other modules (e.g. SaveData, Fios). */
int64_t runtime_file_open(const char *p,int f,int m) { return do_open(p,f,m); }
int64_t runtime_file_close(int fd) { return do_close(fd); }
int64_t runtime_file_read(int fd,void *b,uint64_t n) { return do_read(fd,b,n); }
int64_t runtime_file_pread(int fd,void *b,uint64_t n,int64_t o) { return do_pread(fd,b,n,o); }
int64_t runtime_file_write(int fd,const void *b,uint64_t n) { return do_write(fd,b,n); }
int64_t runtime_file_lseek(int fd,int64_t o,int w) { return do_lseek(fd,o,w); }
int64_t runtime_file_stat(const char *p,void *s) { return do_stat(p,s); }
int64_t runtime_file_fstat(int fd,void *s) { return do_fstat(fd,s); }
int64_t runtime_file_getdents(int fd,char *b,uint64_t n,int64_t *base) { return do_getdents(fd,b,n,base); }
int runtime_file_translate(const char *guest,char *out,size_t size) {
    const int e=translate(guest,out,size);
    return e || !game_path(guest) ? e : runtime_remote_fetch(out); /* avplayer: the movie is read from the host */
}
void runtime_file_report(void) {
    printf("Runtime: files opened=%zu, reads=%zu (%llu bytes), writes=%zu, not found=%zu\n",
           opens,reads,(unsigned long long)bytes_read,writes,missing);
}
