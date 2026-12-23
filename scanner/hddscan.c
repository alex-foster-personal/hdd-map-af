/*
 * hddscan: the disk scanner of hdd-map-af, for macOS. Writes GrandPerspective XML (gzip).
 *   hddscan [options] -o <out.gpscan> <root>
 *
 *   - getattrlistbulk(2) catalogue reads, allocated sizes, zero-byte files and empty folders skipped, only the
 *     first link of a hardlinked inode listed, no mount crossing.
 *   - Threads are tuned at run time: start at 2 workers, add 2 while entries/s keeps rising by CFG_TUNE_GAIN,
 *     stop at the plateau and remember the best count per drive in <state>/tune.txt. SSD = parallel, spinning
 *     disk = one thread in inode order, unknown medium = exit 2 unless --drive says. --priority fast is full
 *     speed; slow is the Darwin background band with at most 4 threads (2 on battery, thermal pressure or a busy
 *     user); auto = slow only when started in the background band (`taskpolicy -b`), else fast.
 *   - Biggest-first: directories are walked largest-first by the previous scan's sizes. --progress FILE streams
 *     JSONL snapshots (statfs line at t=0, then bytes, files and the top 10 depth-2 folders every second). On a
 *     full walk each line also carries "done": the folders whose whole subtree finished since the last line,
 *     [abs path, bytes, files], for folders of at least CFG_DONE_MIN_BYTES and depth at most CFG_DONE_MAX_DEPTH.
 *   - FSEvents incremental: after a full scan the output is hard-linked into <state>/last.gpscan; the next run
 *     replays FSEvents since the stored event id and rescans only the named folders. Any doubt is a loud
 *     "[FALLBACK] full rescan: <reason>": device UUID changed, stored id ahead of current, dropped, wrapped or
 *     root-changed events, the canary event missing (history purged), or the last full scan older than
 *     --full-every hours.
 *   - Reclaimable bytes are measured only on request, because the clone attributes make the walk much slower:
 *     a map scan omits them and says reclaimFigures="lazy"; `--reclaim-of DIR` measures one folder on demand and
 *     `--reclaim` measures every folder. Measured from ATTR_CMNEXT_PRIVATESIZE, CLONEID and CLONE_REFCNT:
 *     reclaim="<bytes deleting it would free>" is private bytes, plus each clone group and hardlinked inode whose
 *     members all sit inside it (charged at their lowest common folder).
 *   Output and state files are readable by their owner only.
 *   Unreadable folders are counted and named on stderr; dataless (iCloud) folders are never materialized
 *   (IOPOL_MATERIALIZE_DATALESS_FILES_OFF) and are counted, not walked; the scanned tree is only read; it
 *   refuses to start or write when free space is under --min-free.
 *
 * Build: clang -O2 -o hddscan hddscan.c -lz -framework CoreServices -framework IOKit -framework CoreFoundation
 * Exit: 0 ok, 1 error, 2 bad usage or unknown drive medium, 3 not enough free space, 4 (--reclaim-of) something
 * could not be read, so the figure is incomplete. The watcher also exits 2 without usable state and 3 when it gives up.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreServices/CoreServices.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <notify.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define VERSION "1"
#define CFG_TUNE_START 2            /* first worker count */
#define CFG_TUNE_STEP 2             /* workers added per rising window */
#define CFG_TUNE_GAIN 1.10          /* a window must beat the last by 10% to keep growing */
#define CFG_TUNE_WINDOW_MS 500
#define CFG_TUNE_PATIENCE 2         /* windows in a row without a gain before settling on the best count */
#define CFG_SLOW_MAX_THREADS 4
#define CFG_FAST_MAX_THREADS 8      /* more threads mostly add kernel contention */
#define CFG_SLOW_CONSTRAINED_THREADS 2
#define CFG_BUSY_IDLE_S 60          /* user input within this many seconds = busy */
#define CFG_BUSY_LOAD_PER_CPU 0.5
#define CFG_HEAVY_FLOOR (1ULL << 30) /* unknown folders with these names are walked as if 1 GB */
#define CFG_TOP_N 10
#define CFG_DONE_MIN_BYTES (64ULL << 20)   /* "done" entries: folders big enough to be a map block */
#define CFG_DONE_MAX_DEPTH 8
#define CFG_RECLAIM_OUT_MIN (64ULL << 20)  /* --reclaim-out lists folders at least this big */
#define CFG_PZ_THREADS 6            /* gzip threads: 6 already hide compression behind formatting, 2 x 1 MB each */
#define CFG_MAX_UNITS (1 << 18)
#define CFG_WARN_LIMIT 50
#define CFG_FSEVENTS_TIMEOUT_S 120
#define CFG_BARRIER_TIMEOUT_S 10    /* the barrier file's own event must arrive within this */
static const char *HEAVY_NAMES[] = {"node_modules", ".git", "Caches", "Containers", "Developer", "target", ".venv",
                                    "DerivedData", "Group Containers", "Application Support", "Library", NULL};

/* ----------------------------------------------------------------------------------- data */
typedef struct Extra { uint64_t priv, fid, cid; uint32_t nlink, cref; } Extra;   /* only for linked/cloned */
typedef struct File { const char *name; uint64_t size; uint32_t cr, mo, ac, x; } File;   /* x: Extra index, 0 = none */
/* The previous scan's folder sizes (biggest-first order): 32 bytes a folder instead of a whole Dir. */
typedef struct PNode { const char *name; uint64_t size; struct PNode **kids; uint32_t nkids, cap; } PNode;
typedef struct Dir Dir;
struct Dir {
    const char *name; Dir *parent; PNode *prior;
    File *files; Dir **dirs; uint64_t *ghosts;       /* ghosts: fileids of hardlinks not emitted (first link wins) */
    uint32_t nfiles, capfiles, ndirs, capdirs, nghosts, capghosts;
    uint32_t cr, mo, ac, depth, tot_files; int32_t unit;
    uint8_t listed;                                  /* written to the output: set by rollup */
    uint8_t scanned, abandoned, queued;                      /* scanned: read_dir ran on it in this run */
    uint32_t left;                                   /* full walks: unfinished children + 1 for itself */
    uint8_t err;                                     /* why this folder is unread (errno, or ERR_TIMEOUT); 0 = read */
    uint64_t own_bytes, tot_bytes, reclaim, budget;  /* budget: prior bytes (SSD) or fileid (HDD inode order) */
};

static void *xmalloc(size_t n) { void *p = malloc(n); if (!p) { perror("malloc"); exit(1); } return p; }
static void *xcalloc(size_t a, size_t b) { void *p = calloc(a, b); if (!p) { perror("calloc"); exit(1); } return p; }
static void *xrealloc(void *p, size_t n) { p = realloc(p, n); if (!p) { perror("realloc"); exit(1); } return p; }

/* per-thread string arena: names are never freed individually */
static __thread char *arena; static __thread size_t arena_left;
static const char *sdup(const char *s) {
    size_t n = strlen(s) + 1;
    if (n > arena_left) { size_t cap = n > (1 << 20) ? n : (1 << 20); arena = xmalloc(cap); arena_left = cap; }
    char *r = arena; memcpy(r, s, n); arena += n; arena_left -= n; return r;
}
/* Bump arena for things never freed one by one (Dir records, file arrays): no per-block malloc overhead, no
 * fragmentation from growing arrays. Zeroed chunks, per thread. */
static __thread char *bump; static __thread size_t bump_left;
static void *arena_alloc(size_t n) {
    n = (n + 7) & ~(size_t)7;
    if (n > bump_left) { size_t cap = n > (1u << 20) ? n : (1u << 20); bump = xcalloc(1, cap); bump_left = cap; }   /* 1 MB: less tail waste per thread */
    void *r = bump; bump += n; bump_left -= n; return r;
}
/* Extra records live in fixed 64K-entry chunks addressed by a 32-bit index (index 0 is never used). */
#define XCHUNK 65536
static Extra *XCH[65536]; static uint32_t XN = 1; static pthread_mutex_t xlock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t extra_new(void) {
    pthread_mutex_lock(&xlock); uint32_t i = XN++;
    if (!XCH[i / XCHUNK]) XCH[i / XCHUNK] = xcalloc(XCHUNK, sizeof(Extra));
    pthread_mutex_unlock(&xlock); return i;
}
#define XAT(i) (&XCH[(i) / XCHUNK][(i) % XCHUNK])
#define FX(f) ((f)->x ? XAT((f)->x) : (Extra *)NULL)
static Dir *dir_new(const char *name, Dir *parent) {
    Dir *d = arena_alloc(sizeof(Dir)); d->name = sdup(name); d->parent = parent; d->unit = -1;
    d->depth = parent ? parent->depth + 1 : 0; if (parent) d->unit = parent->unit; return d;
}
/* Files gather in a per-thread scratch vector and land in d as one exact arena array (files_commit). */
static __thread File *SCR; static __thread uint32_t SCR_N, SCR_CAP;
static void scratch_add(File f) {
    if (SCR_N == SCR_CAP) { SCR_CAP = SCR_CAP ? SCR_CAP * 2 : 1024; SCR = xrealloc(SCR, SCR_CAP * sizeof(File)); }
    SCR[SCR_N++] = f;
}
static void files_commit(Dir *d) {   /* d's files = scratch (d had none: fresh, or reset by a refresh) */
    if (d->nfiles) { fprintf(stderr, "[ERROR] internal: files_commit on a folder that already has files\n"); exit(1); }
    d->nfiles = d->capfiles = SCR_N; d->files = SCR_N ? arena_alloc(SCR_N * sizeof(File)) : NULL;
    if (SCR_N) memcpy(d->files, SCR, SCR_N * sizeof(File));
    SCR_N = 0;
}
static void dir_add_dir(Dir *d, Dir *c) {
    if (d->ndirs == d->capdirs) { d->capdirs = d->capdirs ? d->capdirs * 2 : 4; d->dirs = xrealloc(d->dirs, d->capdirs * sizeof(Dir *)); }
    d->dirs[d->ndirs++] = c;
}
static void dir_add_ghost(Dir *d, uint64_t fid) {
    if (d->nghosts == d->capghosts) { d->capghosts = d->capghosts ? d->capghosts * 2 : 2; d->ghosts = xrealloc(d->ghosts, d->capghosts * 8); }
    d->ghosts[d->nghosts++] = fid;
}
static Dir *dir_child(Dir *d, const char *name) {
    if (!d) return NULL;
    for (uint32_t i = 0; i < d->ndirs; i++) if (!strcmp(d->dirs[i]->name, name)) return d->dirs[i];
    return NULL;
}
/* out = root + "/" + names from the root down; out holds PATH_MAX bytes. 0 = it did not fit and out is cut short. */
static int dir_path(const Dir *d, const char *root, char *out) {
    const Dir *chain[PATH_MAX / 2 + 1]; int n = 0;
    for (const Dir *p = d; p && p->parent && n <= PATH_MAX / 2; p = p->parent) chain[n++] = p;
    size_t o = strlcpy(out, root, PATH_MAX); int i = n - 1;
    for (; i >= 0 && o < PATH_MAX - 1; i--) {
        if (o && out[o - 1] != '/') out[o++] = '/';
        o += strlcpy(out + o, chain[i]->name, PATH_MAX - o);
    }
    return i < 0 && o < PATH_MAX;
}

/* ----------------------------------------------------------------------------------- options + globals */
static struct {
    const char *out, *state, *progress, *drive, *priority, *mode, *threads_arg, *delta, *reclaim_of, *reclaim_out;
    uint64_t min_free; double full_every_h, dir_timeout; int save, reclaim, gzip_level, watch; const char *fda;
} O = {.dir_timeout = 30.0, .reclaim = 0, .gzip_level = 6, .out = NULL, .state = NULL, .drive = "auto", .priority = "auto", .mode = "auto", .threads_arg = "auto", .fda = "auto",
       .min_free = 1000000000ULL, .full_every_h = 24.0, .save = 1};

static char ROOT[PATH_MAX]; static dev_t ROOT_DEV;
static int NCPU, HDD, SLOW, FIXED_THREADS;
static volatile int ALLOWED;                      /* workers allowed to run (auto-tune raises it) */
static uint64_t G_FILES, G_BYTES, G_DIRS, G_ERRS, G_DATALESS, G_ENTRIES, G_DUP_BYTES, G_FILEPROVIDER, G_UNKNOWN, G_NOFDA;
static int HAS_FDA = 1;   /* Full Disk Access, from --fda or the probe in fda_probe() */
static char FDA_WHY[PATH_MAX + 64];
static uint64_t *UNIT_BYTES; static Dir **UNIT_DIR; static int32_t N_UNITS; static pthread_mutex_t unit_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t warn_lock = PTHREAD_MUTEX_INITIALIZER; static int N_WARN;

/* Each unreadable folder carries err="<reason>" (CFG_ERR_ATTR) in the output so the map can mark it; values are errno
 * symbols or "timeout"; anything else is "E<number>". */
#define CFG_ERR_ATTR "err"
#define ERR_TIMEOUT 255
static const struct { int code; const char *name; } ERR_NAMES[] = {
    {EACCES, "EACCES"}, {EPERM, "EPERM"}, {ENOENT, "ENOENT"}, {ENOTDIR, "ENOTDIR"}, {EIO, "EIO"}, {ETIMEDOUT, "ETIMEDOUT"},
    {EINTR, "EINTR"}, {EDEADLK, "EDEADLK"}, {ENXIO, "ENXIO"}, {EBADF, "EBADF"}, {ENOTSUP, "ENOTSUP"}, {ENAMETOOLONG, "ENAMETOOLONG"}, {ERR_TIMEOUT, "timeout"}};
static const char *err_name(int code, char *buf, size_t n) {
    for (size_t i = 0; i < sizeof ERR_NAMES / sizeof *ERR_NAMES; i++) if (ERR_NAMES[i].code == code) return ERR_NAMES[i].name;
    snprintf(buf, n, "E%d", code); return buf;
}
static uint8_t err_code(const char *name) {
    for (size_t i = 0; i < sizeof ERR_NAMES / sizeof *ERR_NAMES; i++) if (!strcmp(ERR_NAMES[i].name, name)) return (uint8_t)ERR_NAMES[i].code;
    int v = name[0] == 'E' ? atoi(name + 1) : 0; return v > 0 && v < ERR_TIMEOUT ? (uint8_t)v : (uint8_t)EIO;
}
static void warn_unreadable(const char *path, int err) {
    pthread_mutex_lock(&warn_lock);
    if (N_WARN++ < CFG_WARN_LIMIT) fprintf(stderr, "[WARN] unreadable: %s (%s)\n", path, strerror(err));
    pthread_mutex_unlock(&warn_lock);
}
static uint64_t free_bytes(const char *p) { struct statfs s; if (statfs(p, &s)) { perror(p); exit(1); } return (uint64_t)s.f_bavail * s.f_bsize; }
static char STATE[PATH_MAX];
static uint64_t SCAN_EVENT_ID;   /* the FSEvents cursor this scan saves: its identity for a delta's base_event_id */
/* --min-free guards the volumes we WRITE to (the output's folder and the state dir), not the scanned one. */
static void require_free(const char *when) {
    char outdir[PATH_MAX]; const char *where[2] = {NULL, NULL};
    if (O.out && strcmp(O.out, "-") && strcmp(O.out, "/dev/null")) {
        strlcpy(outdir, O.out, sizeof outdir); char *sl = strrchr(outdir, '/');
        if (sl) { if (sl == outdir) sl[1] = 0; else *sl = 0; } else strlcpy(outdir, ".", sizeof outdir);
        where[0] = outdir;
    }
    if (O.save && STATE[0]) where[1] = STATE;
    for (int i = 0; i < 2; i++) {
        if (!where[i]) continue;
        uint64_t f = free_bytes(where[i]);
        if (f < O.min_free) {
            fprintf(stderr, "[ERROR] %s: %.2f GB free on the volume of %s is under --min-free %.2f GB; refusing\n", when, f / 1e9, where[i], O.min_free / 1e9);
            exit(3);
        }
    }
}
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* ----------------------------------------------------------------------------------- hardlink set */
/* fileid -> the folder that emits it (the first link seen). owner NULL = released by a refresh, free to claim. */
typedef struct { uint64_t id; Dir *owner; } HEnt;
static pthread_mutex_t hlock = PTHREAD_MUTEX_INITIALIZER; static HEnt *HSET; static size_t HCAP = 1 << 16, HN;
static HEnt *hset_slot(uint64_t id) {
    if (!HSET) HSET = xcalloc(HCAP, sizeof(HEnt));
    if (HN * 2 >= HCAP) {
        size_t nc = HCAP * 2; HEnt *n = xcalloc(nc, sizeof(HEnt));
        for (size_t i = 0; i < HCAP; i++) if (HSET[i].id) { size_t j = (HSET[i].id * 0x9E3779B97F4A7C15ULL) & (nc - 1); while (n[j].id) j = (j + 1) & (nc - 1); n[j] = HSET[i]; }
        free(HSET); HSET = n; HCAP = nc;
    }
    size_t j = (id * 0x9E3779B97F4A7C15ULL) & (HCAP - 1);
    while (HSET[j].id && HSET[j].id != id) j = (j + 1) & (HCAP - 1);
    if (!HSET[j].id) { HSET[j].id = id; HN++; }
    return &HSET[j];
}
static int hset_claim(uint64_t id, Dir *d) {   /* 1 = this link is the one to emit */
    pthread_mutex_lock(&hlock); HEnt *e = hset_slot(id); int first = e->owner == NULL; if (first) e->owner = d; pthread_mutex_unlock(&hlock);
    return first;
}
static void hset_release(uint64_t id, Dir *owner) {   /* only the emitting folder can give a link up */
    pthread_mutex_lock(&hlock); HEnt *e = hset_slot(id); if (e->owner == owner) e->owner = NULL; pthread_mutex_unlock(&hlock);
}

/* ----------------------------------------------------------------------------------- priority queue */
typedef struct { double key; Dir *d; int recurse; } QItem;
static QItem *HEAP; static size_t HEAP_N, HEAP_CAP; static int ACTIVE, DONE;
static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t qcond = PTHREAD_COND_INITIALIZER;
static void heap_push_locked(QItem it) {
    if (HEAP_N == HEAP_CAP) { HEAP_CAP = HEAP_CAP ? HEAP_CAP * 2 : 1024; HEAP = xrealloc(HEAP, HEAP_CAP * sizeof(QItem)); }
    size_t i = HEAP_N++; HEAP[i] = it;
    while (i && HEAP[(i - 1) / 2].key < HEAP[i].key) { QItem t = HEAP[i]; HEAP[i] = HEAP[(i - 1) / 2]; HEAP[(i - 1) / 2] = t; i = (i - 1) / 2; }
}
static QItem heap_pop_locked(void) {
    QItem top = HEAP[0]; HEAP[0] = HEAP[--HEAP_N]; size_t i = 0;
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < HEAP_N && HEAP[l].key > HEAP[m].key) m = l;
        if (r < HEAP_N && HEAP[r].key > HEAP[m].key) m = r;
        if (m == i) break;
        QItem t = HEAP[i]; HEAP[i] = HEAP[m]; HEAP[m] = t; i = m;
    }
    return top;
}
static int is_heavy(const char *n) { for (int i = 0; HEAVY_NAMES[i]; i++) if (!strcmp(HEAVY_NAMES[i], n)) return 1; return 0; }
static double queue_key(Dir *d) {
    if (HDD) return -((double)d->depth * 1e15 + (double)(d->budget % 1000000000000ULL));   /* BFS, inode order */
    return (double)d->budget;
}

/* ----------------------------------------------------------------------------------- the bulk walk */
static int prior_cmp(const void *a, const void *b) { return strcmp((*(PNode *const *)a)->name, (*(PNode *const *)b)->name); }
static PNode *prior_child(PNode *p, const char *name) {
    if (!p || !p->nkids) return NULL;
    PNode key = {.name = name}; PNode *kp = &key;
    PNode **hit = bsearch(&kp, p->kids, p->nkids, sizeof(PNode *), prior_cmp);
    return hit ? *hit : NULL;
}
static void assign_unit(Dir *d) {
    if (d->depth != 2) return;
    pthread_mutex_lock(&unit_lock);
    if (N_UNITS < CFG_MAX_UNITS) { d->unit = N_UNITS; UNIT_DIR[N_UNITS++] = d; }
    pthread_mutex_unlock(&unit_lock);
}
/* children budgets: prior size when known, else an equal share of the parent's unexplained prior bytes */
static void set_budgets(Dir *d, uint32_t first_new) {
    if (HDD) return;   /* inode order: budget already holds the fileid */
    uint64_t known = 0; uint32_t unknown = 0;
    for (uint32_t i = first_new; i < d->ndirs; i++) { Dir *c = d->dirs[i]; c->prior = prior_child(d->prior, c->name); if (c->prior) known += c->prior->size; else unknown++; }
    uint64_t left = d->budget > known ? d->budget - known : 0, share = unknown ? left / unknown : 0;
    for (uint32_t i = first_new; i < d->ndirs; i++) {
        Dir *c = d->dirs[i]; c->budget = c->prior ? c->prior->size : share;
        if (!c->prior && is_heavy(c->name) && c->budget < CFG_HEAVY_FLOOR) c->budget = CFG_HEAVY_FLOOR;
    }
}

#define RD(dst) do { memcpy(&(dst), c, sizeof(dst)); c += sizeof(dst); } while (0)
/* Read one directory's entries into d (files and child Dir stubs). Returns 0 ok, -1 unreadable. */
static int read_dir(Dir *d) {
    char path[PATH_MAX]; int fits = dir_path(d, ROOT, path);
    d->scanned = 1; SCR_N = 0;
    /* a cut-short path could name a different folder, so it is never opened */
    int fd = fits ? open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW) : (errno = ENAMETOOLONG, -1);
    if (fd < 0) { d->err = (uint8_t)(errno ? errno : EIO); __atomic_add_fetch(&G_ERRS, 1, __ATOMIC_RELAXED); warn_unreadable(path, errno); return -1; }
    struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT};
    /* CRTIME and ACCTIME give created/accessed, FLAGS dataless, FILEID hardlinks and HDD order, DEVID + MOUNTSTATUS mounts. */
    al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE |
                    ATTR_CMN_CRTIME | ATTR_CMN_ACCTIME |
                    ATTR_CMN_MODTIME | ATTR_CMN_FLAGS | ATTR_CMN_FILEID | ATTR_CMN_ERROR;
    al.dirattr = ATTR_DIR_MOUNTSTATUS;
    al.fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_ALLOCSIZE;
    al.forkattr = O.reclaim ? ATTR_CMNEXT_PRIVATESIZE | ATTR_CMNEXT_CLONEID | ATTR_CMNEXT_CLONE_REFCNT : 0;
    static __thread char *buf; if (!buf) buf = xmalloc(256 * 1024);
    uint64_t lfiles = 0, lbytes = 0, ldup = 0, lent = 0, ldataless = 0; int failed = 0;
    const char *slash = strrchr(ROOT, '/');   /* the root Dir has no name of its own */
    int in_library = !strcmp(d->parent ? d->name : slash + 1, "Library");
    for (;;) {
        int n = getattrlistbulk(fd, &al, buf, 256 * 1024, FSOPT_ATTR_CMN_EXTENDED);
        if (n < 0) { d->err = (uint8_t)(errno ? errno : EIO); warn_unreadable(path, errno); failed = 1; break; }
        if (n == 0) break;
        char *p = buf;
        for (int i = 0; i < n; i++) {
            char *e = p, *c = e + 4; uint32_t len; memcpy(&len, e, 4);
            attribute_set_t rs; RD(rs);
            uint32_t eerr = 0; if (rs.commonattr & ATTR_CMN_ERROR) RD(eerr);   /* ERROR sits right after RETURNED_ATTRS */
            attrreference_t nref; char *nbase = c; RD(nref); const char *name = nbase + nref.attr_dataoffset;
            dev_t dev = 0; if (rs.commonattr & ATTR_CMN_DEVID) RD(dev);
            fsobj_type_t type = VNON; if (rs.commonattr & ATTR_CMN_OBJTYPE) RD(type);
            struct timespec cr = {0}, mo = {0}, ac = {0};
            if (rs.commonattr & ATTR_CMN_CRTIME) RD(cr);
            if (rs.commonattr & ATTR_CMN_MODTIME) RD(mo);
            if (rs.commonattr & ATTR_CMN_ACCTIME) RD(ac);
            uint32_t flags = 0; if (rs.commonattr & ATTR_CMN_FLAGS) RD(flags);
            uint64_t fid = 0; if (rs.commonattr & ATTR_CMN_FILEID) RD(fid);
            uint32_t mnt = 0; if (rs.dirattr & ATTR_DIR_MOUNTSTATUS) RD(mnt);
            uint32_t nlink = 1; off_t alloc = 0;
            if (rs.fileattr & ATTR_FILE_LINKCOUNT) RD(nlink);
            if (rs.fileattr & ATTR_FILE_ALLOCSIZE) RD(alloc);
            off_t priv = -1; uint64_t cid = 0; uint32_t cref = 0;
            if (rs.forkattr & ATTR_CMNEXT_PRIVATESIZE) RD(priv);
            if (rs.forkattr & ATTR_CMNEXT_CLONEID) RD(cid);
            if (rs.forkattr & ATTR_CMNEXT_CLONE_REFCNT) RD(cref);
            p += len; lent++;
            if (eerr) { char ep[PATH_MAX]; snprintf(ep, sizeof ep, "%s/%s", path, name); warn_unreadable(ep, (int)eerr);
                        __atomic_add_fetch(&G_ERRS, 1, __ATOMIC_RELAXED); continue; }
            if (type == VDIR) {
                if (dev != ROOT_DEV || (mnt & DIR_MNTSTATUS_MNTPOINT)) continue;      /* never cross a mount */
                if (flags & SF_DATALESS) { ldataless++; continue; }                     /* never materialize */
                if (!HAS_FDA && in_library && (!strcmp(name, "Containers") || !strcmp(name, "Group Containers"))) {
                    /* Other apps' data: without Full Disk Access open() can wait on a consent prompt nobody answers.
                       Skipped, counted, reported as UNKNOWN. */
                    __atomic_add_fetch(&G_NOFDA, 1, __ATOMIC_RELAXED);
                    pthread_mutex_lock(&warn_lock);
                    fprintf(stderr, "[WARN] UNKNOWN: %s/%s not read: no Full Disk Access (%s)\n", path, name, FDA_WHY);
                    pthread_mutex_unlock(&warn_lock);
                    continue;
                }
                if (in_library && !strcmp(name, "CloudStorage")) {        /* File Provider roots */
                    __atomic_add_fetch(&G_FILEPROVIDER, 1, __ATOMIC_RELAXED);
                    pthread_mutex_lock(&warn_lock); fprintf(stderr, "[WARN] skipped File Provider root: %s/%s\n", path, name); pthread_mutex_unlock(&warn_lock);
                    continue;
                }
                Dir *s = dir_new(name, d); s->cr = (uint32_t)cr.tv_sec; s->mo = (uint32_t)mo.tv_sec; s->ac = (uint32_t)ac.tv_sec; if (HDD) s->budget = fid;
                dir_add_dir(d, s);
            } else if (type == VREG || type == VLNK) {
                if (alloc <= 0) continue;                                               /* zero-byte files are skipped */
                if (nlink > 1) {
                    if (!hset_claim(fid, d)) { ldup += (uint64_t)alloc; dir_add_ghost(d, fid); continue; }
                }
                File f = {sdup(name), (uint64_t)alloc, (uint32_t)cr.tv_sec, (uint32_t)mo.tv_sec, (uint32_t)ac.tv_sec, 0};
                if (nlink > 1 || cref > 1 || (priv >= 0 && (uint64_t)priv != (uint64_t)alloc)) {
                    f.x = extra_new(); Extra *x = XAT(f.x); x->priv = priv >= 0 ? (uint64_t)priv : (uint64_t)alloc;
                    x->fid = fid; x->cid = cid; x->nlink = nlink; x->cref = cref;
                }
                scratch_add(f); lfiles++; lbytes += (uint64_t)alloc;
            }
        }
    }
    close(fd);
    files_commit(d);
    if (d->capdirs > d->ndirs) { d->dirs = d->ndirs ? xrealloc(d->dirs, d->ndirs * sizeof(Dir *)) : (free(d->dirs), NULL); d->capdirs = d->ndirs; }
    d->own_bytes = lbytes;
    __atomic_add_fetch(&G_FILES, lfiles, __ATOMIC_RELAXED); __atomic_add_fetch(&G_BYTES, lbytes, __ATOMIC_RELAXED);
    __atomic_add_fetch(&G_DUP_BYTES, ldup, __ATOMIC_RELAXED); __atomic_add_fetch(&G_ENTRIES, lent, __ATOMIC_RELAXED);
    __atomic_add_fetch(&G_DATALESS, ldataless, __ATOMIC_RELAXED); __atomic_add_fetch(&G_DIRS, 1, __ATOMIC_RELAXED);
    if (d->unit >= 0) __atomic_add_fetch(&UNIT_BYTES[d->unit], lbytes, __ATOMIC_RELAXED);
    if (failed) __atomic_add_fetch(&G_ERRS, 1, __ATOMIC_RELAXED);
    return failed ? -1 : 0;
}

static void schedule_children(Dir *d, uint32_t first_new) {
    set_budgets(d, first_new);
    uint32_t n = d->ndirs - first_new; if (!n) return;
    for (uint32_t i = first_new; i < d->ndirs; i++) assign_unit(d->dirs[i]);
    pthread_mutex_lock(&qlock); ACTIVE += (int)n;
    for (uint32_t i = first_new; i < d->ndirs; i++) heap_push_locked((QItem){queue_key(d->dirs[i]), d->dirs[i], 1});
    pthread_cond_broadcast(&qcond); pthread_mutex_unlock(&qlock);
}

/* Watchdog slots: a folder that does not answer within --dir-timeout is given up (UNKNOWN) and its slot gets a
 * fresh thread; the stuck thread sees its generation moved on and leaves without touching the tree. */
#define MAX_SLOTS 256
static Dir *CUR_D[MAX_SLOTS]; static double CUR_T[MAX_SLOTS]; static int CUR_REC[MAX_SLOTS];
/* Given-up folders. The stuck thread may still write into one, so nothing touches its parent's list while workers run
 * (a parent can be mid-refresh in the same incremental run); swap_abandoned() puts a timeout stub in its place once the
 * walk is over and the tree is single-threaded again. */
static Dir **ABANDONED; static size_t NABANDONED, CAPABANDONED; static unsigned GEN[MAX_SLOTS]; static pthread_t TH[MAX_SLOTS];
static void refresh_dir(Dir *d, int deep);
static int STREAM_DONE; static void subtree_finish(Dir *d);
static size_t REFRESH_LEFT;   /* incremental refresh items still queued or running */
static void swap_abandoned(void) {
    for (size_t k = 0; k < NABANDONED; k++) {
        Dir *d = ABANDONED[k], *p = d->parent; if (!p) continue;
        Dir *stub = dir_new(d->name, p); stub->cr = d->cr; stub->mo = d->mo; stub->ac = d->ac;
        stub->unit = d->unit; stub->scanned = 1; stub->err = ERR_TIMEOUT;
        for (uint32_t i = 0; i < p->ndirs; i++) if (p->dirs[i] == d) { p->dirs[i] = stub; break; }   /* absent: its parent dropped it */
    }
}
static void *worker(void *arg) {
    int id = (int)(intptr_t)arg;
    pthread_mutex_lock(&qlock); unsigned gen = GEN[id]; pthread_mutex_unlock(&qlock);
    for (;;) {
        pthread_mutex_lock(&qlock);
        while (!DONE && GEN[id] == gen && (!HEAP_N || id >= ALLOWED)) pthread_cond_wait(&qcond, &qlock);
        if (DONE || GEN[id] != gen) { pthread_mutex_unlock(&qlock); return NULL; }
        QItem it = heap_pop_locked(); CUR_D[id] = it.d; CUR_T[id] = now_s(); CUR_REC[id] = it.recurse; pthread_mutex_unlock(&qlock);
        uint32_t before = it.d->ndirs;
        if (it.recurse >= 2) refresh_dir(it.d, it.recurse == 3);   /* incremental phase 1, in parallel */
        else read_dir(it.d);
        pthread_mutex_lock(&qlock);
        if (GEN[id] != gen) { pthread_mutex_unlock(&qlock); return NULL; }   /* given up on while we were stuck */
        CUR_D[id] = NULL; pthread_mutex_unlock(&qlock);
        if (it.recurse == 1) {
            if (STREAM_DONE) it.d->left = it.d->ndirs - before + 1;   /* set before any child can finish */
            schedule_children(it.d, before);
            if (STREAM_DONE) subtree_finish(it.d);
        }
        if (it.d->prior) { free(it.d->prior->kids); free(it.d->prior); it.d->prior = NULL; }   /* children hold their own nodes now */
        pthread_mutex_lock(&qlock);
        if (it.recurse >= 2 && --REFRESH_LEFT == 0) pthread_cond_broadcast(&qcond);
        if (--ACTIVE == 0) { DONE = 1; pthread_cond_broadcast(&qcond); }
        pthread_mutex_unlock(&qlock);
    }
}

/* ----------------------------------------------------------------------------------- environment probes */
static char DRIVE_KEY[MNAMELEN + 32];
static int medium_is_ssd(const char *root) {   /* 1 ssd, 0 rotational, -1 unknown */
    struct statfs sf; if (statfs(root, &sf)) { perror(root); exit(1); }
    const char *b = sf.f_mntfromname; if (!strncmp(b, "/dev/", 5)) b += 5;
    snprintf(DRIVE_KEY, sizeof DRIVE_KEY, "%s", sf.f_mntfromname);
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOBSDNameMatching(kIOMainPortDefault, 0, b));
    if (!s) return -1;
    CFTypeRef ch = IORegistryEntrySearchCFProperty(s, kIOServicePlane, CFSTR("Device Characteristics"), NULL,
                                                   kIORegistryIterateRecursively | kIORegistryIterateParents);
    IOObjectRelease(s);
    if (!ch || CFGetTypeID(ch) != CFDictionaryGetTypeID()) return -1;
    CFStringRef m = CFDictionaryGetValue(ch, CFSTR("Medium Type"));
    int r = -1;
    if (m && CFStringCompare(m, CFSTR("Solid State"), 0) == kCFCompareEqualTo) r = 1;
    else if (m && CFStringCompare(m, CFSTR("Rotational"), 0) == kCFCompareEqualTo) r = 0;
    CFRelease(ch); return r;
}
static int on_battery(void) {
    CFTypeRef blob = IOPSCopyPowerSourcesInfo(); if (!blob) return 0;
    CFStringRef t = IOPSGetProvidingPowerSourceType(blob);
    int r = t && CFStringCompare(t, CFSTR(kIOPMBatteryPowerKey), 0) == kCFCompareEqualTo; CFRelease(blob); return r;
}
static int thermal_pressure(void) {
    int tok; uint64_t st = 0;
    if (notify_register_check("com.apple.system.thermalpressurelevel", &tok) != NOTIFY_STATUS_OK) return 0;
    notify_get_state(tok, &st); notify_cancel(tok); return st > 0;
}
static double user_idle_s(void) {
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOHIDSystem"));
    if (!s) return 1e9;
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, CFSTR("HIDIdleTime"), kCFAllocatorDefault, 0); IOObjectRelease(s);
    int64_t ns = 0; if (v) { CFNumberGetValue(v, kCFNumberSInt64Type, &ns); CFRelease(v); }
    return v ? ns / 1e9 : 1e9;
}
static int user_busy(void) { double la[1]; getloadavg(la, 1); return user_idle_s() < CFG_BUSY_IDLE_S || la[0] > CFG_BUSY_LOAD_PER_CPU * NCPU; }

static int tune_load(void) {
    char p[PATH_MAX]; snprintf(p, sizeof p, "%s/tune.txt", STATE); FILE *f = fopen(p, "r"); if (!f) return 0;
    char key[MNAMELEN + 32]; int best = 0, v;
    while (fscanf(f, "%1055s %d", key, &v) == 2) if (!strcmp(key, DRIVE_KEY)) best = v;
    fclose(f); return best;
}
static void tune_save(int best) {
    if (!O.save) return;
    char p[PATH_MAX], tmp[PATH_MAX]; snprintf(p, sizeof p, "%s/tune.txt", STATE); snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *in = fopen(p, "r"), *out = fopen(tmp, "w"); if (!out) { perror(tmp); exit(1); }
    char key[MNAMELEN + 32]; int v;
    if (in) { while (fscanf(in, "%1055s %d", key, &v) == 2) if (strcmp(key, DRIVE_KEY)) fprintf(out, "%s %d\n", key, v); fclose(in); }
    fprintf(out, "%s %d\n", DRIVE_KEY, best); fclose(out); rename(tmp, p);
}

/* ----------------------------------------------------------------------------------- controller: tuning + progress */
static double BARRIER_S, LOAD_S, TOTALS_S, EMIT_S, SAVE_S, REPLAY_S, DELTA_S, DELTA_AT_S, FILE_AT_S;
static uint64_t BASE_EVENT_ID; static size_t DELTA_BYTES;
static FILE *PROGRESS; static double T0; static int NSLOTS;
static long BOOT_EPOCH, UPTIME_S; static int FIRST_SINCE_BOOT; static int TUNED_BEST; static const char *TUNE_NOTE = "";
static int unit_cmp(const void *a, const void *b) {
    uint64_t x = UNIT_BYTES[*(const int32_t *)a], y = UNIT_BYTES[*(const int32_t *)b]; return x < y ? 1 : x > y ? -1 : 0;
}
static void jesc_to(FILE *f, const char *s) {
    for (; *s; s++) { if (*s == '"' || *s == '\\') fputc('\\', f); if ((unsigned char)*s < 0x20) fprintf(f, "\\u%04x", *s); else fputc(*s, f); }
}
static void jesc(const char *s) { jesc_to(PROGRESS, s); }
/* subtree completion on full walks. tot_bytes/tot_files run as subtree sums during the walk (collect() resets
 * and recomputes them afterwards); a folder is done when its own read and every child subtree have finished. */
static Dir **DONE_Q; static size_t DONE_N, DONE_CAP; static pthread_mutex_t done_lock = PTHREAD_MUTEX_INITIALIZER;
static void subtree_finish(Dir *d) {
    while (d && __atomic_sub_fetch(&d->left, 1, __ATOMIC_ACQ_REL) == 0) {
        uint64_t b = __atomic_add_fetch(&d->tot_bytes, d->own_bytes, __ATOMIC_ACQ_REL);
        uint32_t f = __atomic_add_fetch(&d->tot_files, d->nfiles, __ATOMIC_ACQ_REL);
        if (b >= CFG_DONE_MIN_BYTES && d->depth <= CFG_DONE_MAX_DEPTH) {
            pthread_mutex_lock(&done_lock);
            if (DONE_N == DONE_CAP) { DONE_CAP = DONE_CAP ? DONE_CAP * 2 : 256; DONE_Q = xrealloc(DONE_Q, DONE_CAP * sizeof *DONE_Q); }
            DONE_Q[DONE_N++] = d; pthread_mutex_unlock(&done_lock);
        }
        if (d->parent) { __atomic_add_fetch(&d->parent->tot_bytes, b, __ATOMIC_ACQ_REL); __atomic_add_fetch(&d->parent->tot_files, f, __ATOMIC_ACQ_REL); }
        d = d->parent;
    }
}
static void progress_done(void) {
    pthread_mutex_lock(&done_lock); size_t n = DONE_N; Dir **q = DONE_Q; DONE_N = 0; DONE_CAP = 0; DONE_Q = NULL; pthread_mutex_unlock(&done_lock);
    fputs("\"done\":[", PROGRESS);
    for (size_t i = 0; i < n; i++) {
        char path[PATH_MAX]; dir_path(q[i], ROOT, path);
        fputs(i ? ",[\"" : "[\"", PROGRESS); jesc(path); fprintf(PROGRESS, "\",%llu,%u]", q[i]->tot_bytes, q[i]->tot_files);
    }
    fputs("],", PROGRESS); free(q);
}
static const char *MODE_DONE; static char FALLBACK[512];   /* defined with the FSEvents code */
static volatile int MODE_DECIDED;   /* tuning waits for it: FSEvents replay time must not train the thread count */
static void progress_line(double t, int final) {
    if (!PROGRESS) return;
    int32_t n = N_UNITS; int32_t *idx = xmalloc((n ? n : 1) * sizeof(int32_t)); for (int32_t i = 0; i < n; i++) idx[i] = i;
    qsort(idx, n, sizeof(int32_t), unit_cmp);
    fprintf(PROGRESS, "{\"t\":%.3f,\"bytes\":%llu,\"files\":%llu,\"dirs\":%llu,\"queue\":%zu,\"threads\":%d,%s",
            t, G_BYTES, G_FILES, G_DIRS, HEAP_N, ALLOWED, final ? "\"final\":true," : "");
    fprintf(PROGRESS, "\"mode\":\"%s\",", MODE_DECIDED || final ? MODE_DONE : "starting");   /* what kind of run this is, and why it walks fully */
    if (FALLBACK[0]) { fputs("\"fallback\":\"", PROGRESS); jesc(FALLBACK); fputs("\",", PROGRESS); }
    if (STREAM_DONE) progress_done();
    fputs("\"top\":[", PROGRESS);
    for (int32_t i = 0; i < n && i < CFG_TOP_N; i++) {
        Dir *u = UNIT_DIR[idx[i]]; fputs(i ? ",[\"" : "[\"", PROGRESS); jesc(u->parent->name); fputc('/', PROGRESS); jesc(u->name);
        fprintf(PROGRESS, "\",%llu]", UNIT_BYTES[idx[i]]);
    }
    fputs("]}\n", PROGRESS); fflush(PROGRESS); free(idx);
}
static void *controller(void *arg) {
    (void)arg; int tune_started = 0;
    double last_t = T0, next_progress = T0 + 1.0, best_rate = 0; uint64_t last_ent = 0; int tuning = !FIXED_THREADS && !HDD, best = ALLOWED, misses = 0;
    int cap = SLOW ? (on_battery() || thermal_pressure() || user_busy() ? CFG_SLOW_CONSTRAINED_THREADS : CFG_SLOW_MAX_THREADS) : (NCPU < CFG_FAST_MAX_THREADS ? NCPU : CFG_FAST_MAX_THREADS);
    for (;;) {
        usleep(50 * 1000);
        pthread_mutex_lock(&qlock); int done = DONE; pthread_mutex_unlock(&qlock);
        if (done) break;
        double t = now_s();
        for (int id = 0; id < NSLOTS; id++) {
            pthread_mutex_lock(&qlock);
            Dir *d = CUR_D[id];
            if (d && t - CUR_T[id] > O.dir_timeout && !DONE) {
                char path[PATH_MAX]; dir_path(d, ROOT, path);
                CUR_D[id] = NULL; GEN[id]++; __atomic_store_n(&d->abandoned, 1, __ATOMIC_RELEASE); G_UNKNOWN++;
                if (NABANDONED == CAPABANDONED) { CAPABANDONED = CAPABANDONED ? CAPABANDONED * 2 : 16; ABANDONED = xrealloc(ABANDONED, CAPABANDONED * sizeof(Dir *)); }
                ABANDONED[NABANDONED++] = d;
                if (CUR_REC[id] >= 2 && --REFRESH_LEFT == 0) pthread_cond_broadcast(&qcond);   /* phase 1 must not wait on it */
                if (STREAM_DONE && d->parent) subtree_finish(d->parent);   /* the given-up child no longer holds its parent open */
                fprintf(stderr, "[WARN] UNKNOWN: %s did not answer within --dir-timeout %.0f s; its size is not counted\n", path, O.dir_timeout);
                pthread_detach(TH[id]);
                if (pthread_create(&TH[id], NULL, worker, (void *)(intptr_t)id)) { perror("pthread_create"); exit(1); }
                if (--ACTIVE == 0) DONE = 1;
                pthread_cond_broadcast(&qcond);
            }
            pthread_mutex_unlock(&qlock);
        }
        if (tuning && !tune_started) {
            if (MODE_DECIDED) { tuning = !FIXED_THREADS; tune_started = 1; last_t = t; last_ent = G_ENTRIES; }   /* incremental runs do not tune */
        } else if (tuning && (t - last_t) * 1000 >= CFG_TUNE_WINDOW_MS) {
            uint64_t ent = G_ENTRIES; double rate = (ent - last_ent) / (t - last_t); last_ent = ent; last_t = t;
            /* hill climb with patience: one noisy window (another process, a slow folder) must not end the search */
            if (rate > best_rate * CFG_TUNE_GAIN) { best_rate = rate; best = ALLOWED; misses = 0; } else misses++;
            pthread_mutex_lock(&qlock);
            if (misses >= CFG_TUNE_PATIENCE || ALLOWED >= cap) { ALLOWED = best; tuning = 0; TUNED_BEST = best; TUNE_NOTE = "plateau"; }
            else ALLOWED = ALLOWED + CFG_TUNE_STEP > cap ? cap : ALLOWED + CFG_TUNE_STEP;
            pthread_cond_broadcast(&qcond); pthread_mutex_unlock(&qlock);
        }
        if (t >= next_progress) { progress_line(t - T0, 0); next_progress += 1.0; }
    }
    if (tuning) { TUNED_BEST = best; TUNE_NOTE = "scan ended while tuning"; }
    return NULL;
}

/* ----------------------------------------------------------------------------------- tree loader (state + prior) */
static void unescape(char *s) {
    char *w = s;
    for (char *r = s; *r;) {
        if (*r == '&') {
            if (!strncmp(r, "&amp;", 5)) { *w++ = '&'; r += 5; continue; }
            if (!strncmp(r, "&lt;", 4)) { *w++ = '<'; r += 4; continue; }
            if (!strncmp(r, "&gt;", 4)) { *w++ = '>'; r += 4; continue; }
            if (!strncmp(r, "&quot;", 6)) { *w++ = '"'; r += 6; continue; }
            if (r[1] == '#') { char *e; long v = strtol(r + 2, &e, 10); if (*e == ';') { *w++ = (char)v; r = e + 1; continue; } }
        }
        if ((unsigned char)r[0] == 0xE2 && (unsigned char)r[1] == 0x90 && (unsigned char)r[2] >= 0x80 && (unsigned char)r[2] < 0xA0) {
            *w++ = (char)((unsigned char)r[2] - 0x80); r += 3; continue;   /* Control Picture back to the control byte */
        }
        *w++ = *r++;
    }
    *w = 0;
}
static uint32_t fast_time(const char *v) {   /* "YYYY-MM-DDTHH:MM:SSZ" -> epoch, no libc tz work */
    int y = atoi(v), m = atoi(v + 5), d = atoi(v + 8), H = atoi(v + 11), M = atoi(v + 14), S = atoi(v + 17);
    y -= m <= 2; int era = (y >= 0 ? y : y - 399) / 400; unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = (long)era * 146097 + (long)doe - 719468;
    return (uint32_t)(days * 86400 + H * 3600 + M * 60 + S);
}
typedef struct { char *name, *scanner, *err; uint64_t size, priv, id, nl, clone, cref; uint32_t cr, mo, ac; int has_priv; } Attrs;
/* One left-to-right pass over key="value" pairs; values are NUL-terminated in place (the line is ours). */
static void parse_attrs(char *line, Attrs *a) {
    memset(a, 0, sizeof *a); a->nl = 1;
    for (char *p = strchr(line, ' '); p; ) {
        char *k = p + 1, *eq = strchr(k, '='); if (!eq || eq[1] != '"') break;
        char *v = eq + 2, *e = strchr(v, '"'); if (!e) break;
        *eq = 0; *e = 0; p = e + 1; if (*p != ' ') p = NULL;
        switch (k[0]) {
            case 'n': if (!strcmp(k, "name")) a->name = v; else if (!strcmp(k, "nl")) a->nl = strtoull(v, NULL, 10); break;
            case 's': if (!strcmp(k, "size")) a->size = strtoull(v, NULL, 10); else if (!strcmp(k, "scanner")) a->scanner = v; break;
            case 'c': if (!strcmp(k, "created")) a->cr = fast_time(v); else if (!strcmp(k, "clone")) a->clone = strtoull(v, NULL, 10);
                      else if (!strcmp(k, "cref")) a->cref = strtoull(v, NULL, 10); break;
            case 'm': if (!strcmp(k, "modified")) a->mo = fast_time(v); break;
            case 'a': if (!strcmp(k, "accessed")) a->ac = fast_time(v); break;
            case 'p': if (!strcmp(k, "priv")) { a->priv = strtoull(v, NULL, 10); a->has_priv = 1; } break;
            case 'i': if (!strcmp(k, "id")) a->id = strtoull(v, NULL, 10); break;
            case 'e': if (!strcmp(k, CFG_ERR_ATTR)) a->err = v; break;
            default: break;
        }
    }
}
/* Loads an hddscan output. with_files=0 keeps folder totals only (the biggest-first prior). NULL if not ours. */
static Dir *load_tree(const char *path) {
    gzFile g = gzopen(path, "rb"); if (!g) return NULL;
    gzbuffer(g, 1 << 20);
    static char line[1 << 16]; Dir *root = NULL, *cur = NULL; int ours = 0; Attrs a; SCR_N = 0;
    while (gzgets(g, line, sizeof line)) {
        if (line[0] != '<') continue;
        if (line[1] == 'F' && line[2] == 'i') {   /* <File */
            if (!cur) break;
            parse_attrs(line, &a); cur->own_bytes += a.size;
            if (!a.name) continue;
            unescape(a.name);
            File f = {sdup(a.name), a.size, a.cr, a.mo, a.ac, 0};
            uint64_t priv = a.has_priv ? a.priv : a.size;
            if (a.nl > 1 || a.cref > 1 || priv != a.size) {
                f.x = extra_new(); Extra *x = XAT(f.x); x->priv = priv; x->fid = a.id; x->cid = a.clone;
                x->nlink = (uint32_t)a.nl; x->cref = (uint32_t)a.cref;
                if (a.nl > 1) hset_claim(x->fid, cur);
            }
            scratch_add(f);
        } else if (line[1] == 'F' && line[2] == 'o') {   /* <Folder */
            if (cur && !cur->nfiles && SCR_N) files_commit(cur);   /* a folder's files precede its subfolders */
            parse_attrs(line, &a);
            if (!a.name) { fprintf(stderr, "[WARN] state: folder line without name\n"); break; }
            unescape(a.name); Dir *d = dir_new(cur ? a.name : "", cur); d->cr = a.cr; d->mo = a.mo; d->ac = a.ac;
            if (a.err) d->err = err_code(a.err);   /* still unread until a walk reads it */
            if (cur) dir_add_dir(cur, d); else root = d;
            cur = d;
        } else if (line[1] == '/' && line[2] == 'F' && line[3] == 'o') {   /* </Folder> */
            if (!cur) break;
            if (!cur->nfiles && SCR_N) files_commit(cur);
            if (cur->capdirs > cur->ndirs) { cur->dirs = xrealloc(cur->dirs, cur->ndirs * sizeof(Dir *)); cur->capdirs = cur->ndirs; }
            Dir *d = cur; cur = d->parent; d->tot_bytes += d->own_bytes; if (cur) cur->tot_bytes += d->tot_bytes;
        } else if (!strncmp(line, "<ScanInfo ", 10)) {
            parse_attrs(line, &a); ours = a.scanner && !strcmp(a.scanner, "hddscan"); if (!ours) break;
        }
    }
    int clean = gzeof(g); gzclose(g);
    if (!ours || !root || cur || !clean) { if (ours) fprintf(stderr, "[WARN] state %s is truncated or malformed; ignored\n", path); return NULL; }
    return root;
}

/* Folder sizes only, from the last hddscan output: the biggest-first prior. NULL if absent or not ours. */
static PNode *load_prior(const char *path) {
    gzFile g = gzopen(path, "rb"); if (!g) return NULL;
    gzbuffer(g, 1 << 20);
    static char line[1 << 16]; PNode **stack = xmalloc(sizeof(PNode *) * 4096); int depth = 0, ours = 0; PNode *root = NULL; Attrs a;
    while (gzgets(g, line, sizeof line)) {
        if (line[0] != '<') continue;
        if (line[1] == 'F' && line[2] == 'i') {
            if (!depth) break;
            char *sz = strstr(line, " size=\""); if (sz) stack[depth - 1]->size += strtoull(sz + 7, NULL, 10);
        } else if (line[1] == 'F' && line[2] == 'o') {
            if (depth == 4096) break;
            parse_attrs(line, &a); if (!a.name) break; unescape(a.name);
            PNode *n = xcalloc(1, sizeof(PNode)); n->name = sdup(a.name);
            if (depth) {
                PNode *p = stack[depth - 1];
                if (p->nkids == p->cap) { p->cap = p->cap ? p->cap * 2 : 4; p->kids = xrealloc(p->kids, p->cap * sizeof(PNode *)); }
                p->kids[p->nkids++] = n;
            } else root = n;
            stack[depth++] = n;
        } else if (line[1] == '/' && line[2] == 'F' && line[3] == 'o') {
            if (!depth) break;
            PNode *n = stack[--depth];
            if (n->nkids) { n->kids = xrealloc(n->kids, n->nkids * sizeof(PNode *)); n->cap = n->nkids; qsort(n->kids, n->nkids, sizeof(PNode *), prior_cmp); }
            if (depth) stack[depth - 1]->size += n->size;
        } else if (!strncmp(line, "<ScanInfo ", 10)) {
            parse_attrs(line, &a); ours = a.scanner && !strcmp(a.scanner, "hddscan"); if (!ours) break;
        }
    }
    int clean = gzeof(g); gzclose(g); free(stack);
    if (!ours || !root || depth || !clean) { if (ours) fprintf(stderr, "[WARN] prior %s is truncated or malformed; ignored\n", path); return NULL; }
    return root;
}

/* ----------------------------------------------------------------------------------- totals, reclaim, emit */
typedef struct { uint64_t key; uint32_t seen, need; Dir *lca; uint64_t bytes; } Group;
typedef struct { Group *v; size_t cap, n; } GMap;
static Group *gmap_get(GMap *m, uint64_t key) {
    if (m->n * 2 >= m->cap) {
        size_t nc = m->cap ? m->cap * 2 : 1024; Group *nv = xcalloc(nc, sizeof(Group));
        for (size_t i = 0; i < m->cap; i++) if (m->v[i].key) { size_t j = (m->v[i].key * 0x9E3779B97F4A7C15ULL) & (nc - 1); while (nv[j].key) j = (j + 1) & (nc - 1); nv[j] = m->v[i]; }
        free(m->v); m->v = nv; m->cap = nc;
    }
    size_t j = (key * 0x9E3779B97F4A7C15ULL) & (m->cap - 1);
    while (m->v[j].key && m->v[j].key != key) j = (j + 1) & (m->cap - 1);
    if (!m->v[j].key) { m->v[j].key = key; m->n++; }
    return &m->v[j];
}
static Dir *lca(Dir *a, Dir *b) {
    if (!a) return b;
    while (a->depth > b->depth) a = a->parent;
    while (b->depth > a->depth) b = b->parent;
    while (a != b) { a = a->parent; b = b->parent; }
    return a;
}
static GMap LINKS, CLONES;
static void collect(Dir *d) {   /* post-order: totals, own reclaim, group membership */
    d->tot_bytes = 0; d->tot_files = 0; d->reclaim = 0;
    for (uint32_t i = 0; i < d->nfiles; i++) {
        File *f = &d->files[i]; d->tot_bytes += f->size; d->tot_files++;
        Extra *x = FX(f);
        if (!x) { d->reclaim += f->size; continue; }
        if (x->nlink > 1) { Group *g = gmap_get(&LINKS, x->fid); g->seen++; g->need = x->nlink; g->lca = lca(g->lca, d); g->bytes = x->priv; }
        else d->reclaim += x->priv;
        if (x->cref > 1 && x->cid) {
            Group *g = gmap_get(&CLONES, x->cid); g->seen++; g->need = x->cref; g->lca = lca(g->lca, d);
            uint64_t shared = f->size > x->priv ? f->size - x->priv : 0; if (shared > g->bytes) g->bytes = shared;
        }
    }
    for (uint32_t i = 0; i < d->nghosts; i++) { Group *g = gmap_get(&LINKS, d->ghosts[i]); g->seen++; g->lca = lca(g->lca, d); }
    for (uint32_t i = 0; i < d->ndirs; i++) collect(d->dirs[i]);
}
static void rollup(Dir *d) {
    d->listed = d->err || d->nfiles || d->nghosts;
    for (uint32_t i = 0; i < d->ndirs; i++) { rollup(d->dirs[i]); d->tot_bytes += d->dirs[i]->tot_bytes; d->tot_files += d->dirs[i]->tot_files; d->reclaim += d->dirs[i]->reclaim; d->listed |= d->dirs[i]->listed; }
}
static void compute_totals(Dir *root) {
    collect(root);
    for (int k = 0; k < 2; k++) {
        GMap *m = k ? &CLONES : &LINKS;
        for (size_t i = 0; i < m->cap; i++) { Group *g = &m->v[i]; if (g->key && g->lca && g->need && g->seen >= g->need) g->lca->reclaim += g->bytes; }   /* collect set own; rollup adds children */
    }
    rollup(root);
}

/* Output. Plain XML goes through a 1 MB buffer. Gzip output is compressed in parallel, pigz style: the XML is cut
 * into PZ_CHUNK pieces, each deflated by a pool thread into its own gzip member, and the members are written in
 * order. Concatenated members are one valid gzip stream (RFC 1952), which Python's gzip and zlib read as one file. */
#define OBUF (1 << 20)
#define PZ_CHUNK (512 << 10)
#define PZ_MAX_SLOTS 32
typedef struct { char *in; size_t n; unsigned char *out; size_t outcap, outn; int state; } PzSlot;   /* 0 free 1 filled 2 busy 3 done */
static PzSlot PZ[PZ_MAX_SLOTS]; static int PZ_SLOTS, PZ_STOP; static pthread_t PZ_TH[PZ_MAX_SLOTS / 2];
static pthread_mutex_t pzlock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t pzcond = PTHREAD_COND_INITIALIZER;
static void *pz_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&pzlock); PzSlot *sl = NULL;
        while (!PZ_STOP && !sl) { for (int i = 0; i < PZ_SLOTS && !sl; i++) if (PZ[i].state == 1) sl = &PZ[i]; if (!sl && !PZ_STOP) pthread_cond_wait(&pzcond, &pzlock); }
        if (!sl) { pthread_mutex_unlock(&pzlock); return NULL; }
        sl->state = 2; pthread_mutex_unlock(&pzlock);
        z_stream zs = {0};
        if (deflateInit2(&zs, O.gzip_level, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) { fprintf(stderr, "[ERROR] deflateInit2\n"); exit(1); }
        zs.next_in = (Bytef *)sl->in; zs.avail_in = (uInt)sl->n; zs.next_out = sl->out; zs.avail_out = (uInt)sl->outcap;
        if (deflate(&zs, Z_FINISH) != Z_STREAM_END) { fprintf(stderr, "[ERROR] deflate did not finish a chunk\n"); exit(1); }
        sl->outn = zs.total_out; deflateEnd(&zs);
        pthread_mutex_lock(&pzlock); sl->state = 3; pthread_cond_broadcast(&pzcond); pthread_mutex_unlock(&pzlock);
    }
}
typedef struct { FILE *f; int gz; uint64_t written; char *buf; size_t n, cap, seq, wseq; } Out;
static void owrite(Out *o, const void *p, size_t n) {
    if (fwrite(p, 1, n, o->f) != n) { fprintf(stderr, "[ERROR] write failed: %s\n", strerror(errno)); exit(1); }
    if (((o->written + n) >> 23) != (o->written >> 23)) require_free("while writing the output");
    o->written += n;
}
static void pz_write_oldest(Out *o) {
    PzSlot *sl = &PZ[o->wseq % PZ_SLOTS];
    pthread_mutex_lock(&pzlock); while (sl->state != 3) pthread_cond_wait(&pzcond, &pzlock); pthread_mutex_unlock(&pzlock);
    owrite(o, sl->out, sl->outn); sl->state = 0; o->wseq++;
}
static void oflush(Out *o) {
    if (!o->n) return;
    if (!o->gz) { owrite(o, o->buf, o->n); o->n = 0; return; }
    PzSlot *sl = &PZ[o->seq % PZ_SLOTS];
    pthread_mutex_lock(&pzlock); sl->n = o->n; sl->state = 1; pthread_cond_broadcast(&pzcond); pthread_mutex_unlock(&pzlock);
    o->seq++;
    if (o->seq - o->wseq >= (size_t)PZ_SLOTS) pz_write_oldest(o);   /* frees the slot the next chunk will use */
    o->buf = PZ[o->seq % PZ_SLOTS].in; o->n = 0;
}
static inline void oput(Out *o, const char *s, size_t n) {
    if (o->n + n > o->cap) oflush(o);
    memcpy(o->buf + o->n, s, n); o->n += n;
}
/* umask only covers new files. Regular files only: never change the mode of /dev/null or a pipe. */
static void owner_only(FILE *f, const char *path) {
    struct stat st;
    if (!fstat(fileno(f), &st) && S_ISREG(st.st_mode) && fchmod(fileno(f), 0600)) { perror(path); exit(1); }
}
static void out_open(Out *o, const char *path, int gz) {
    memset(o, 0, sizeof *o); o->gz = gz;
    o->f = !strcmp(path, "-") ? stdout : fopen(path, "w"); if (!o->f) { perror(path); exit(1); }
    if (o->f != stdout) owner_only(o->f, path);
    if (!gz) { o->cap = OBUF; o->buf = xmalloc(OBUF); return; }
    int nth = NCPU < 2 ? 1 : NCPU / 2 > CFG_PZ_THREADS ? CFG_PZ_THREADS : NCPU / 2;
    if (SLOW && nth > CFG_SLOW_MAX_THREADS) nth = CFG_SLOW_MAX_THREADS;
    PZ_SLOTS = nth * 2; PZ_STOP = 0;
    for (int i = 0; i < PZ_SLOTS; i++) {
        if (!PZ[i].in) { PZ[i].in = xmalloc(PZ_CHUNK); PZ[i].outcap = compressBound(PZ_CHUNK) + 64; PZ[i].out = xmalloc(PZ[i].outcap); }
        PZ[i].state = 0;
    }
    for (int i = 0; i < nth; i++) if (pthread_create(&PZ_TH[i], NULL, pz_worker, NULL)) { perror("pthread_create"); exit(1); }
    o->cap = PZ_CHUNK; o->buf = PZ[0].in;
}
static void out_close(Out *o, const char *path) {
    oflush(o);
    if (o->gz) {
        while (o->wseq < o->seq) pz_write_oldest(o);
        pthread_mutex_lock(&pzlock); PZ_STOP = 1; pthread_cond_broadcast(&pzcond); pthread_mutex_unlock(&pzlock);
        int nth = PZ_SLOTS / 2; for (int i = 0; i < nth; i++) pthread_join(PZ_TH[i], NULL);
    } else free(o->buf);
    if (o->f == stdout) { if (fflush(stdout)) { perror("stdout"); exit(1); } }
    else if (fclose(o->f)) { perror(path); exit(1); }
}
static void oputs(Out *o, const char *s) { oput(o, s, strlen(s)); }
static void oesc(Out *o, const char *s) {
    for (; *s; s++) switch (*s) {
        case '&': oputs(o, "&amp;"); break; case '<': oputs(o, "&lt;"); break; case '>': oputs(o, "&gt;"); break;
        case '"': oputs(o, "&quot;"); break;
        /* A control byte in a name becomes its Unicode Control Picture U+2400+c: "&#2;" is legal only in XML 1.1, and an
 * XML 1.0 parser rejects it; unescape() maps it back. */
        default: if ((unsigned char)*s < 0x20) { char cp[3] = {(char)0xE2, (char)0x90, (char)(0x80 + *s)}; oput(o, cp, 3); }
                 else oput(o, s, 1);
    }
}
static void put2(char *p, unsigned v) { p[0] = (char)('0' + v / 10); p[1] = (char)('0' + v % 10); }
static void ots(Out *o, const char *k, uint32_t t) {   /* " k=\"YYYY-MM-DDTHH:MM:SSZ\"" without gmtime/strftime */
    long days = (long)(t / 86400); unsigned secs = t % 86400;
    long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097; unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; long y = (long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9; y += m <= 2;
    char b[48]; size_t kl = strlen(k); b[0] = ' '; memcpy(b + 1, k, kl); char *p = b + 1 + kl;
    *p++ = '='; *p++ = '"'; put2(p, (unsigned)(y / 100)); put2(p + 2, (unsigned)(y % 100)); p[4] = '-'; put2(p + 5, m); p[7] = '-';
    put2(p + 8, d); p[10] = 'T'; put2(p + 11, secs / 3600); p[13] = ':'; put2(p + 14, secs / 60 % 60); p[16] = ':';
    put2(p + 17, secs % 60); p[19] = 'Z'; p[20] = '"'; oput(o, b, (size_t)(p + 21 - b));
}
static void emit(Out *o, Dir *d, const char *name) {
    char b[160];
    oputs(o, "<Folder name=\""); oesc(o, name); oputs(o, "\""); ots(o, "created", d->cr); ots(o, "modified", d->mo); ots(o, "accessed", d->ac);
    if (d->err) { char eb[16]; oputs(o, " " CFG_ERR_ATTR "=\""); oputs(o, err_name(d->err, eb, sizeof eb)); oputs(o, "\""); }
    if (O.reclaim) { snprintf(b, sizeof b, " reclaim=\"%llu\">\n", d->reclaim); oputs(o, b); } else oputs(o, ">\n");   /* lazy: absent = not measured */
    for (uint32_t i = 0; i < d->nfiles; i++) {
        File *f = &d->files[i]; oputs(o, "<File name=\""); oesc(o, f->name);
        snprintf(b, sizeof b, "\" size=\"%llu\"", f->size); oputs(o, b);
        ots(o, "created", f->cr); ots(o, "modified", f->mo); ots(o, "accessed", f->ac);
        Extra *x = FX(f);
        if (x) {
            if (x->priv != f->size) { snprintf(b, sizeof b, " priv=\"%llu\"", x->priv); oputs(o, b); }
            if (x->nlink > 1) { snprintf(b, sizeof b, " id=\"%llu\" nl=\"%u\"", x->fid, x->nlink); oputs(o, b); }
            if (x->cref > 1) { snprintf(b, sizeof b, " clone=\"%llu\" cref=\"%u\"", x->cid, x->cref); oputs(o, b); }
        }
        oputs(o, "/>\n");
    }
    for (uint32_t i = 0; i < d->ndirs; i++) if (d->dirs[i]->listed) emit(o, d->dirs[i], d->dirs[i]->name);   /* empty folders are left out, unless they lead to an unread folder or a further hard link */
    oputs(o, "</Folder>\n");
}
static const char *MODE_DONE = "full"; static char FALLBACK[512];
/* Local APFS snapshots (Time Machine or OS update) pin blocks: deleting files frees nothing they still hold, so
 * every reclaim= figure overstates until they are thinned. Counted per volume with diskutil (no root needed). */
static int count_snapshots(const char *path) {   /* -1 = could not tell */
    struct statfs sf; if (statfs(path, &sf) || strchr(sf.f_mntfromname, '\'')) return -1;   /* quoted for the shell below */
    char cmd[MNAMELEN + 64]; snprintf(cmd, sizeof cmd, "/usr/sbin/diskutil apfs listSnapshots -plist '%s' 2>/dev/null", sf.f_mntfromname);
    FILE *p = popen(cmd, "r"); if (!p) return -1;
    char line[1024]; int n = 0, plist = 0;
    while (fgets(line, sizeof line, p)) { if (strstr(line, "<plist")) plist = 1; if (strstr(line, "<key>SnapshotName</key>")) n++; }
    int rc = pclose(p); return (rc == 0 && plist) ? n : -1;
}
static int N_SNAPS = -1; static char SNAP_TEXT[16] = "UNKNOWN";
static void *snapshot_thread(void *arg) { (void)arg; N_SNAPS = count_snapshots(ROOT); return NULL; }
static void write_scan(const char *path, Dir *root, int gz) {
    require_free("before writing the output");
    Out o; out_open(&o, path, gz);
    struct statfs sf; statfs(ROOT, &sf);
    size_t ml = strlen(sf.f_mntonname); const char *rel = ROOT;
    int under = !strncmp(ROOT, sf.f_mntonname, ml);
    if (under) { rel = ROOT + ml; while (*rel == '/') rel++; } else { while (*rel == '/') rel++; }
    char b[1024]; time_t now = time(NULL); struct tm tm; gmtime_r(&now, &tm); char ts[32]; strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);
    snprintf(b, sizeof b, "<?xml version=\"1.1\" encoding=\"UTF-8\"?>\n<GrandPerspectiveScanDump appVersion=\"4\" formatVersion=\"7\">\n"
             "<ScanInfo volumePath=\"");
    oputs(&o, b); oesc(&o, under ? sf.f_mntonname : "/");
    snprintf(b, sizeof b, "\" volumeSize=\"%llu\" freeSpace=\"%llu\" scanTime=\"%s\" fileSizeMeasure=\"physical\" "
             "scanner=\"hddscan\" scannerVersion=\"" VERSION "\" scanMode=\"%s\" eventId=\"%llu\" unreadableFolders=\"%llu\" datalessFolders=\"%llu\" fileProviderSkipped=\"%llu\" unknownFolders=\"%llu\" fullDiskAccess=\"%s\" noFdaSkipped=\"%llu\" localSnapshots=\"%s\" reclaimFigures=\"%s\" uptimeS=\"%ld\" firstScanSinceBoot=\"%d\" threads=\"%d\">\n",
             (unsigned long long)sf.f_blocks * sf.f_bsize, (unsigned long long)sf.f_bavail * sf.f_bsize, ts,
             MODE_DONE, (unsigned long long)SCAN_EVENT_ID, G_ERRS, G_DATALESS, G_FILEPROVIDER, G_UNKNOWN, HAS_FDA ? "yes" : "no", G_NOFDA, SNAP_TEXT, O.reclaim ? "measured" : "lazy", UPTIME_S, FIRST_SINCE_BOOT, ALLOWED);
    oputs(&o, b);
    emit(&o, root, *rel ? rel : ROOT);
    oputs(&o, "</ScanInfo>\n</GrandPerspectiveScanDump>\n");
    out_close(&o, path);
}

/* ----------------------------------------------------------------------------------- FSEvents */
typedef struct { char *path; uint32_t flags; int hist; uint64_t id; } Ev;   /* hist: replayed before HistoryDone */
static Ev *EVS; static size_t NEV, CAPEV; static int HIST_DONE; static dispatch_semaphore_t EV_SEM;
static volatile int MARKER_WRITTEN, MARKER_SEEN; static char MARKER_DIR[PATH_MAX];
static int path_under(const char *ev, const char *base);
static void fsev_cb(ConstFSEventStreamRef s, void *info, size_t n, void *paths, const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
    (void)s; (void)info; char **ps = paths;
    for (size_t i = 0; i < n; i++) {
        if (flags[i] & kFSEventStreamEventFlagHistoryDone) { if (!HIST_DONE) { HIST_DONE = 1; dispatch_semaphore_signal(EV_SEM); } continue; }
        if (MARKER_WRITTEN && path_under(ps[i], MARKER_DIR)) MARKER_SEEN = 1;
        if (NEV == CAPEV) { CAPEV = CAPEV ? CAPEV * 2 : 256; EVS = xrealloc(EVS, CAPEV * sizeof(Ev)); }
        EVS[NEV++] = (Ev){strdup(ps[i]), flags[i], !HIST_DONE, ids[i]};
    }
}
/* Replays history since `since` for the root (a) and the canary dir (b), then writes a file into the barrier dir (c)
 * and waits for its live event: fseventsd delivers in order, so every change made before this run is in EVS once
 * the barrier arrives. The barrier lives apart from the canary so it can never pass for the canary. */
static void fsevents_replay(uint64_t since, const char *a, const char *b, const char *c) {
    strlcpy(MARKER_DIR, c, sizeof MARKER_DIR);
    CFStringRef pa = CFStringCreateWithCString(NULL, a, kCFStringEncodingUTF8), pb = CFStringCreateWithCString(NULL, b, kCFStringEncodingUTF8),
                pc = CFStringCreateWithCString(NULL, c, kCFStringEncodingUTF8);
    const void *v[3] = {pa, pb, pc}; CFArrayRef arr = CFArrayCreate(NULL, v, 3, &kCFTypeArrayCallBacks);
    EV_SEM = dispatch_semaphore_create(0);
    FSEventStreamRef st = FSEventStreamCreate(NULL, fsev_cb, NULL, arr, since, 0.0, kFSEventStreamCreateFlagNoDefer);
    if (!st) { fprintf(stderr, "[ERROR] FSEventStreamCreate failed\n"); exit(1); }
    dispatch_queue_t q = dispatch_queue_create("hddscan.fsevents", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(st, q);
    if (!FSEventStreamStart(st)) { fprintf(stderr, "[ERROR] FSEventStreamStart failed\n"); exit(1); }
    long rc = dispatch_semaphore_wait(EV_SEM, dispatch_time(DISPATCH_TIME_NOW, (int64_t)CFG_FSEVENTS_TIMEOUT_S * NSEC_PER_SEC));
    if (rc) { fprintf(stderr, "[ERROR] FSEvents replay did not reach HistoryDone in %d s\n", CFG_FSEVENTS_TIMEOUT_S); exit(1); }
    char mp[PATH_MAX]; snprintf(mp, sizeof mp, "%s/now", c);
    MARKER_WRITTEN = 1;
    FILE *f = fopen(mp, "w"); if (!f) { perror(mp); exit(1); } fprintf(f, "%ld\n", (long)time(NULL)); fclose(f);
    double t0 = now_s();
    while (!MARKER_SEEN && now_s() - t0 < CFG_BARRIER_TIMEOUT_S) { FSEventStreamFlushSync(st); usleep(20 * 1000); }
    FSEventStreamStop(st); FSEventStreamInvalidate(st); FSEventStreamRelease(st);
    BARRIER_S = now_s() - t0;
}
static void device_uuid(char *out, size_t cap) {
    out[0] = 0; CFUUIDRef u = FSEventsCopyUUIDForDevice(ROOT_DEV); if (!u) return;
    CFStringRef s = CFUUIDCreateString(NULL, u); CFStringGetCString(s, out, (CFIndex)cap, kCFStringEncodingUTF8); CFRelease(s); CFRelease(u);
}

/* ----------------------------------------------------------------------------------- state */
typedef struct { char root[PATH_MAX], uuid[64]; uint64_t event_id; long full_at; int reclaim, fda; } Meta;
static int meta_load(Meta *m) {
    char p[PATH_MAX]; snprintf(p, sizeof p, "%s/meta.txt", STATE); FILE *f = fopen(p, "r"); if (!f) return 0;
    char k[32], v[PATH_MAX]; memset(m, 0, sizeof *m);
    while (fscanf(f, "%31s %1023[^\n]", k, v) == 2) {
        if (!strcmp(k, "root")) strlcpy(m->root, v, sizeof m->root); else if (!strcmp(k, "uuid")) strlcpy(m->uuid, v, sizeof m->uuid);
        else if (!strcmp(k, "event_id")) m->event_id = strtoull(v, NULL, 10); else if (!strcmp(k, "full_at")) m->full_at = strtol(v, NULL, 10); else if (!strcmp(k, "fda")) m->fda = atoi(v) + 1;
        else if (!strcmp(k, "reclaim")) m->reclaim = atoi(v);
    }
    fclose(f); return m->event_id != 0;
}
static void meta_save(const Meta *m) {
    char p[PATH_MAX], t[PATH_MAX]; snprintf(p, sizeof p, "%s/meta.txt", STATE); snprintf(t, sizeof t, "%s.tmp", p);
    FILE *f = fopen(t, "w"); if (!f) { perror(t); exit(1); }
    fprintf(f, "root %s\nuuid %s\nevent_id %llu\nfull_at %ld\nreclaim %d\nfda %d\n", m->root, m->uuid, m->event_id, m->full_at, m->reclaim, HAS_FDA); fclose(f);
    if (rename(t, p)) { perror(p); exit(1); }
}
static void links_save(Dir *root) {   /* ghost hardlinks (not in the XML) so an incremental run keeps reclaim exact */
    char p[PATH_MAX], t[PATH_MAX], dp[PATH_MAX]; snprintf(p, sizeof p, "%s/links.txt", STATE); snprintf(t, sizeof t, "%s.tmp", p);
    FILE *f = fopen(t, "w"); if (!f) { perror(t); exit(1); }
    Dir **stack = xmalloc(sizeof(Dir *) * 1024); size_t n = 0, cap = 1024; stack[n++] = root;
    while (n) {
        Dir *d = stack[--n];
        if (d->nghosts) { dir_path(d, "", dp); for (uint32_t i = 0; i < d->nghosts; i++) fprintf(f, "%llu\t%s\n", d->ghosts[i], dp); }
        for (uint32_t i = 0; i < d->ndirs; i++) { if (n == cap) { cap *= 2; stack = xrealloc(stack, cap * sizeof(Dir *)); } stack[n++] = d->dirs[i]; }
    }
    free(stack); fclose(f); if (rename(t, p)) { perror(p); exit(1); }
}
static Dir *find_rel(Dir *root, const char *rel, int create) {   /* rel: "a/b/c" or "" */
    Dir *d = root; char buf[PATH_MAX]; strlcpy(buf, rel, sizeof buf);
    for (char *tok = strtok(buf, "/"); tok; tok = strtok(NULL, "/")) {
        Dir *c = dir_child(d, tok);
        if (!c) {
            if (!create) return NULL;
            c = dir_new(tok, d); dir_add_dir(d, c);
            char p[PATH_MAX]; struct stat st; dir_path(c, ROOT, p);
            if (!lstat(p, &st)) { c->cr = (uint32_t)st.st_birthtimespec.tv_sec; c->mo = (uint32_t)st.st_mtimespec.tv_sec; c->ac = (uint32_t)st.st_atimespec.tv_sec; }
        }
        d = c;
    }
    return d;
}
static void links_load(Dir *root) {
    char p[PATH_MAX], line[PATH_MAX + 32]; snprintf(p, sizeof p, "%s/links.txt", STATE); FILE *f = fopen(p, "r"); if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t'); if (!tab) continue; *tab = 0; char *rel = tab + 1; rel[strcspn(rel, "\n")] = 0;
        Dir *d = find_rel(root, rel[0] == '/' ? rel + 1 : rel, 0); if (d) { uint64_t id = strtoull(line, NULL, 10); dir_add_ghost(d, id); hset_claim(id, d); }
    }
    fclose(f);
}
static void touch_canary(uint64_t id) {
    char p[PATH_MAX]; snprintf(p, sizeof p, "%s/canary/touch", STATE); FILE *f = fopen(p, "w"); if (!f) { perror(p); exit(1); }
    fprintf(f, "%llu\n", id); fclose(f);
}
static void save_state(const char *out_path, Dir *root, uint64_t event_id, long full_at) {
    if (!O.save) return;
    char last[PATH_MAX], tmp[PATH_MAX]; snprintf(last, sizeof last, "%s/last.gpscan", STATE); snprintf(tmp, sizeof tmp, "%s.tmp", last);
    unlink(tmp);
    struct stat st;
    if (!out_path || !strcmp(out_path, "-") || stat(out_path, &st) || !S_ISREG(st.st_mode) || link(out_path, tmp)) {
        if (out_path && strcmp(out_path, "-") && !stat(out_path, &st) && S_ISREG(st.st_mode))
            fprintf(stderr, "[WARN] could not hard-link %s into the state dir (%s); writing a second copy\n", out_path, strerror(errno));
        write_scan(tmp, root, 1);
    }
    if (rename(tmp, last)) { perror(last); exit(1); }
    links_save(root);
    char uuid[64]; device_uuid(uuid, sizeof uuid);
    Meta m = {0}; strlcpy(m.root, ROOT, sizeof m.root); strlcpy(m.uuid, uuid, sizeof m.uuid); m.event_id = event_id; m.full_at = full_at; m.reclaim = O.reclaim;
    meta_save(&m);
    touch_canary(event_id);   /* its event lands after event_id: the next run must replay it, or history was purged */
}

/* ----------------------------------------------------------------------------------- incremental */
static int path_under(const char *ev, const char *base) {   /* FSEvents may report /System/Volumes/Data-relative or firmlinked paths */
    char fl[PATH_MAX]; size_t bl = strlen(base);
    if (!strncmp(ev, base, bl) && (ev[bl] == 0 || ev[bl] == '/')) return 1;
    snprintf(fl, sizeof fl, "/System/Volumes/Data%s", ev);
    if (!strncmp(fl, base, bl) && (fl[bl] == 0 || fl[bl] == '/')) return 1;
    if (!strncmp(base, "/System/Volumes/Data/", 21)) return path_under(ev, base + 20);
    return 0;
}
static int rel_of(const char *ev, char *rel) {   /* event path -> path relative to ROOT, 0 if outside */
    const char *alts[2] = {ev, NULL}; char fl[PATH_MAX];
    if (strncmp(ev, "/System/Volumes/Data/", 21)) { snprintf(fl, sizeof fl, "/System/Volumes/Data%s", ev); alts[1] = fl; }
    size_t rl = strlen(ROOT);
    for (int i = 0; i < 2 && alts[i]; i++) {
        const char *p = alts[i];
        if (!strncmp(p, ROOT, rl) && (p[rl] == 0 || p[rl] == '/' || (rl == 1))) {
            const char *r = p + rl; while (*r == '/') r++; strlcpy(rel, r, PATH_MAX);
            size_t n = strlen(rel); while (n && rel[n - 1] == '/') rel[--n] = 0; return 1;
        }
    }
    return 0;
}
/* A full walk skips these folders when it meets them below the root; a root already inside one is scanned. */
static int skipped_below_root(const char *full, const char *folder) { return strstr(full, folder) && !strstr(ROOT, folder); }
static void drop_child(Dir *parent, Dir *c) {
    for (uint32_t i = 0; i < parent->ndirs; i++) if (parent->dirs[i] == c) { parent->dirs[i] = parent->dirs[--parent->ndirs]; return; }
}
static void release_links(Dir *d, int recursive) {   /* let a re-read of these folders emit their links again */
    for (uint32_t i = 0; i < d->nfiles; i++) { Extra *x = FX(&d->files[i]); if (x && x->nlink > 1) hset_release(x->fid, d); }
    if (recursive) for (uint32_t i = 0; i < d->ndirs; i++) release_links(d->dirs[i], 1);
}
static pthread_mutex_t rlock = PTHREAD_MUTEX_INITIALIZER;   /* FRESH, REMOVED and the STALE maps: refreshes run in parallel */
static char **REMOVED; static size_t NREMOVED, CAPREMOVED;   /* rel paths of folders that vanished (delta) */
static void note_removed(Dir *d) {
    char p[PATH_MAX]; dir_path(d, "", p);
    pthread_mutex_lock(&rlock);
    if (NREMOVED == CAPREMOVED) { CAPREMOVED = CAPREMOVED ? CAPREMOVED * 2 : 64; REMOVED = xrealloc(REMOVED, CAPREMOVED * sizeof(char *)); }
    REMOVED[NREMOVED++] = strdup(p[0] == '/' ? p + 1 : p);
    pthread_mutex_unlock(&rlock);
}
static GMap STALE_CLONES, STALE_LINKS; static Dir **FRESH; static size_t NFRESH, CAPFRESH;
/* Rescan one folder's own entries; keep known subtrees, queue new subfolders. deep=1 rewalks everything. */
static void refresh_dir(Dir *d, int deep) {
    if (d->scanned) return;   /* already re-read in this run (an ancestor's event created it) */
    char path[PATH_MAX]; dir_path(d, ROOT, path);
    struct stat st;
    if (lstat(path, &st) || !S_ISDIR(st.st_mode) || st.st_dev != ROOT_DEV) {   /* gone since phase 1a looked: unreadable now */
        d->err = (uint8_t)(errno ? errno : ENOENT); __atomic_add_fetch(&G_ERRS, 1, __ATOMIC_RELAXED); warn_unreadable(path, errno ? errno : ENOENT); return;
    }
    d->err = 0;
    release_links(d, deep);
    pthread_mutex_lock(&rlock);
    for (uint32_t i = 0; i < d->nfiles; i++) {   /* a link or clone sibling may be gone: the others' nlink / size move */
        Extra *x = FX(&d->files[i]); if (!x) continue;
        if (x->cref > 1) gmap_get(&STALE_CLONES, x->cid)->seen = 1;
        if (x->nlink > 1) gmap_get(&STALE_LINKS, x->fid)->seen = 1;
    }
    for (uint32_t i = 0; i < d->nghosts; i++) gmap_get(&STALE_LINKS, d->ghosts[i])->seen = 1;
    pthread_mutex_unlock(&rlock);
    Dir **old = d->dirs; uint32_t nold = d->ndirs; d->dirs = NULL; d->ndirs = d->capdirs = 0;
    d->files = NULL; d->nfiles = d->capfiles = 0; d->nghosts = 0; d->own_bytes = 0;   /* old arena array is abandoned */
    d->cr = (uint32_t)st.st_birthtimespec.tv_sec; d->mo = (uint32_t)st.st_mtimespec.tv_sec; d->ac = (uint32_t)st.st_atimespec.tv_sec;
    read_dir(d);
    if (__atomic_load_n(&d->abandoned, __ATOMIC_ACQUIRE)) return;   /* given up while reading: the tree no longer wants it */
    Dir **kept = xmalloc(sizeof(Dir *) * (d->ndirs + 1)), **fresh = xmalloc(sizeof(Dir *) * (d->ndirs + 1)); uint32_t nk = 0, nf = 0;
    for (uint32_t i = 0; i < d->ndirs; i++) {
        Dir *keep = NULL;
        if (!deep) for (uint32_t j = 0; j < nold; j++) if (old[j] && !strcmp(old[j]->name, d->dirs[i]->name)) { keep = old[j]; old[j] = NULL; break; }
        if (keep) { keep->cr = d->dirs[i]->cr; keep->mo = d->dirs[i]->mo; keep->ac = d->dirs[i]->ac; kept[nk++] = keep; }
        else fresh[nf++] = d->dirs[i];
    }
    for (uint32_t j = 0; j < nold; j++)   /* vanished subfolders (a given-up one may still be written by its thread) */
        if (old[j]) { if (!__atomic_load_n(&old[j]->abandoned, __ATOMIC_ACQUIRE)) release_links(old[j], 1); note_removed(old[j]); }
    memcpy(d->dirs, kept, nk * sizeof(Dir *)); memcpy(d->dirs + nk, fresh, nf * sizeof(Dir *));
    free(kept); free(fresh); free(old);
    set_budgets(d, nk);
    pthread_mutex_lock(&rlock);
    for (uint32_t i = nk; i < d->ndirs; i++) {   /* fresh (unknown) children: walked recursively after all events */
        assign_unit(d->dirs[i]);
        if (NFRESH == CAPFRESH) { CAPFRESH = CAPFRESH ? CAPFRESH * 2 : 256; FRESH = xrealloc(FRESH, CAPFRESH * sizeof(Dir *)); }
        FRESH[NFRESH++] = d->dirs[i];
    }
    pthread_mutex_unlock(&rlock);
}
static int gmap_has(const GMap *m, uint64_t key) {
    if (!m->cap) return 0;
    size_t j = (key * 0x9E3779B97F4A7C15ULL) & (m->cap - 1);
    while (m->v[j].key) { if (m->v[j].key == key) return 1; j = (j + 1) & (m->cap - 1); }
    return 0;
}
/* Untouched folders that hold a link or clone sibling of something a refresh changed: re-read them, because
 * a ghost hardlink must take over a deleted first link, and clone members' private sizes move when a sibling goes. */
static void promote_ghosts(Dir *root) {
    if (!STALE_LINKS.n && !STALE_CLONES.n) return;
    Dir **stack = xmalloc(sizeof(Dir *) * 1024); size_t n = 0, cap = 1024, n_reread = 0; stack[n++] = root;
    while (n) {
        Dir *d = stack[--n]; int hit = 0;
        if (__atomic_load_n(&d->abandoned, __ATOMIC_ACQUIRE)) continue;   /* its thread may still be writing it */
        for (uint32_t g = 0; g < d->nghosts && !hit && !d->scanned; g++) hit = gmap_has(&STALE_LINKS, d->ghosts[g]);
        for (uint32_t f = 0; f < d->nfiles && !hit && !d->scanned; f++) {
            Extra *x = FX(&d->files[f]);
            hit = x && ((x->cref > 1 && gmap_has(&STALE_CLONES, x->cid)) || (x->nlink > 1 && gmap_has(&STALE_LINKS, x->fid)));
        }
        if (hit && !d->scanned) { n_reread++; refresh_dir(d, 0); }
        for (uint32_t i = 0; i < d->ndirs; i++) { if (n == cap) { cap *= 2; stack = xrealloc(stack, cap * sizeof(Dir *)); } stack[n++] = d->dirs[i]; }
    }
    free(stack);
    if (n_reread) fprintf(stderr, "[INFO] re-read %zu untouched folders that share a hardlink or clone with a changed one\n", n_reread);
}
static int cmp_depth(const void *a, const void *b) {
    const char *x = ((const Ev *)a)->path, *y = ((const Ev *)b)->path; int dx = 0, dy = 0;
    for (; *x; x++) dx += *x == '/'; for (; *y; y++) dy += *y == '/'; return dx - dy;
}
/* ----------------------------------------------------------------------------------- watcher (--watch) */
/* Why: replaying a long FSEvents history can take tens of seconds, while replaying the last few seconds is quick.
 * `hddscan --watch` keeps a live stream from the state's cursor (meta event_id) that remembers each changed folder once
 * (flags OR'd, newest id). A changed-only run asks it for a snapshot (watch.req + SIGUSR1), takes the folders changed
 * after its cursor from <state>/watch.tsv and replays only since the snapshot's `upto`. No watcher, a stale answer or
 * a mismatch = the normal history replay, said on stderr: slower, never wrong. The watcher never touches the tree
 * state (last.gpscan, meta).
 * watch.tsv line 1: hddscan-watch/1 req= uuid= root= cover_from= pruned_to= upto= canary_id= entries= (tab separated)
 * then: <id> TAB <flags> TAB <path> for every folder whose newest event is after pruned_to. */
#define CFG_WATCH_LATENCY_S 1.0
#define CFG_WATCH_TICK_S 5          /* parent check and pruning against the map's cursor */
#define CFG_WATCH_WAIT_S 3.0        /* a changed-only run waits this long for the snapshot it asked for */
#define CFG_WATCH_MAX_ENTRIES 400000   /* beyond this the watcher stops (bounded memory); runs replay history instead */
#define CFG_WATCH_MAX_RESTARTS 20   /* stream restarts after drop notices before the watcher gives up */
typedef struct { char *path; uint32_t flags; uint64_t id; } WEnt;
static WEnt *WT; static size_t WT_CAP, WT_N;   /* open addressing on path, linear probing; path NULL = empty slot */
static uint64_t W_COVER, W_PRUNED, W_UPTO, W_CANARY, W_RESTART_FROM; static int W_RESTARTS; static pid_t W_PPID;
static FSEventStreamRef W_STREAM; static dispatch_queue_t W_Q; static char W_UUID[64], W_CANARY_DIR[PATH_MAX];
static uint64_t fnv1a(const char *s) { uint64_t h = 1469598103934665603ULL; for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ULL; return h; }
static void wt_put(char *path, uint32_t flags, uint64_t id) {   /* takes ownership of path */
    if (WT_N * 2 >= WT_CAP) {
        size_t oc = WT_CAP; WEnt *old = WT; WT_CAP = oc ? oc * 2 : 4096; WT = xcalloc(WT_CAP, sizeof *WT); WT_N = 0;
        for (size_t i = 0; i < oc; i++) if (old[i].path) wt_put(old[i].path, old[i].flags, old[i].id);
        free(old);
    }
    size_t i = fnv1a(path) & (WT_CAP - 1);
    while (WT[i].path && strcmp(WT[i].path, path)) i = (i + 1) & (WT_CAP - 1);
    if (WT[i].path) { WT[i].flags |= flags; if (id > WT[i].id) WT[i].id = id; free(path); return; }
    WT[i] = (WEnt){path, flags, id}; WT_N++;
}
static void wt_prune(uint64_t cursor) {   /* drop folders whose newest event the map has already scanned past */
    if (cursor <= W_PRUNED) return;
    size_t oc = WT_CAP; WEnt *old = WT; WT = xcalloc(oc ? oc : 4096, sizeof *WT); WT_CAP = oc ? oc : 4096; WT_N = 0;
    for (size_t i = 0; i < oc; i++) { if (!old[i].path) continue; if (old[i].id > cursor) wt_put(old[i].path, old[i].flags, old[i].id); else free(old[i].path); }
    free(old); W_PRUNED = cursor;
}
static void watch_stream_start(uint64_t since);
static void watch_cb(ConstFSEventStreamRef s, void *info, size_t n, void *paths, const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
    (void)s; (void)info; char **ps = paths;
    const uint32_t DROPPED = kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped;
    for (size_t i = 0; i < n; i++) {
        if (W_RESTART_FROM) return;   /* a restart is queued: everything after its id is delivered again */
        uint32_t f = flags[i];
        if (f & kFSEventStreamEventFlagHistoryDone) { if (ids[i] > W_UPTO) W_UPTO = ids[i]; continue; }
        if (f & (kFSEventStreamEventFlagEventIdsWrapped | kFSEventStreamEventFlagRootChanged)) {
            fprintf(stderr, "[ERROR] watch: event flags 0x%x on %s; stopping (changed-only runs replay history instead)\n", f, ps[i]); exit(3);
        }
        if (f & DROPPED) {   /* our queue overflowed: ask again from the last id fully delivered, nothing is lost */
            if (++W_RESTARTS > CFG_WATCH_MAX_RESTARTS) { fprintf(stderr, "[ERROR] watch: %d drop notices in a row; stopping\n", W_RESTARTS); exit(3); }
            W_RESTART_FROM = W_UPTO ? W_UPTO : W_COVER;
            dispatch_async(W_Q, ^{ uint64_t from = W_RESTART_FROM; FSEventStreamStop(W_STREAM); FSEventStreamInvalidate(W_STREAM);
                                   FSEventStreamRelease(W_STREAM); W_RESTART_FROM = 0; watch_stream_start(from); });
            fprintf(stderr, "[WARN] watch: drop notice 0x%x; restarting the stream from id %llu (restart %d)\n", f, W_UPTO, W_RESTARTS);
            return;
        }
        W_RESTARTS = 0;
        if (ids[i] > W_UPTO) W_UPTO = ids[i];
        if (path_under(ps[i], W_CANARY_DIR)) { if (ids[i] > W_CANARY) W_CANARY = ids[i]; continue; }
        if (path_under(ps[i], STATE)) continue;   /* the state dir's own writes, this watcher's snapshot included */
        wt_put(strdup(ps[i]), f, ids[i]);
        if (WT_N > CFG_WATCH_MAX_ENTRIES) { fprintf(stderr, "[ERROR] watch: over %d changed folders since the last scan; stopping\n", CFG_WATCH_MAX_ENTRIES); exit(3); }
    }
}
static void watch_stream_start(uint64_t since) {
    CFStringRef pa = CFStringCreateWithCString(NULL, ROOT, kCFStringEncodingUTF8), pb = CFStringCreateWithCString(NULL, W_CANARY_DIR, kCFStringEncodingUTF8);
    const void *v[2] = {pa, pb}; CFArrayRef arr = CFArrayCreate(NULL, v, 2, &kCFTypeArrayCallBacks);
    W_STREAM = FSEventStreamCreate(NULL, watch_cb, NULL, arr, since, CFG_WATCH_LATENCY_S, kFSEventStreamCreateFlagNone);
    CFRelease(arr); CFRelease(pa); CFRelease(pb);
    if (!W_STREAM) { fprintf(stderr, "[ERROR] watch: FSEventStreamCreate failed\n"); exit(1); }
    FSEventStreamSetDispatchQueue(W_STREAM, W_Q);
    if (!FSEventStreamStart(W_STREAM)) { fprintf(stderr, "[ERROR] watch: FSEventStreamStart failed\n"); exit(1); }
}
static void watch_write(void) {   /* on SIGUSR1: echo the request nonce so the asker knows the snapshot is its own */
    char rp[PATH_MAX], p[PATH_MAX], t[PATH_MAX], req[128] = "";
    snprintf(rp, sizeof rp, "%s/watch.req", STATE); snprintf(p, sizeof p, "%s/watch.tsv", STATE); snprintf(t, sizeof t, "%s.tmp", p);
    FILE *r = fopen(rp, "r"); if (r) { if (!fgets(req, sizeof req, r)) req[0] = 0; fclose(r); req[strcspn(req, "\n\t")] = 0; }
    Meta m; if (meta_load(&m)) wt_prune(m.event_id);
    FILE *f = fopen(t, "w"); if (!f) { perror(t); exit(1); }
    fprintf(f, "hddscan-watch/1\treq=%s\tuuid=%s\troot=%s\tcover_from=%llu\tpruned_to=%llu\tupto=%llu\tcanary_id=%llu\tentries=%zu\n",
            req, W_UUID, ROOT, W_COVER, W_PRUNED, W_UPTO, W_CANARY, WT_N);
    for (size_t i = 0; i < WT_CAP; i++) if (WT[i].path) fprintf(f, "%llu\t%u\t%s\n", WT[i].id, WT[i].flags, WT[i].path);
    if (fclose(f) || rename(t, p)) { perror(p); exit(1); }
}
static int watch_main(void) {
    char lp[PATH_MAX]; snprintf(lp, sizeof lp, "%s/watch.lock", STATE);
    int fd = open(lp, O_RDWR | O_CREAT, 0644); if (fd < 0) { perror(lp); return 1; }
    if (flock(fd, LOCK_EX | LOCK_NB)) { fprintf(stderr, "[OK] watch: another watcher holds %s; nothing to do\n", lp); return 0; }
    char pid[32]; int pl = snprintf(pid, sizeof pid, "%d\n", (int)getpid());
    if (ftruncate(fd, 0) || pwrite(fd, pid, (size_t)pl, 0) != pl) { perror(lp); return 1; }
    Meta m; if (!meta_load(&m)) { fprintf(stderr, "[ERROR] watch: no map state in %s yet (run a scan first)\n", STATE); return 2; }
    if (strcmp(m.root, ROOT)) { fprintf(stderr, "[ERROR] watch: state is for %s, not %s\n", m.root, ROOT); return 2; }
    device_uuid(W_UUID, sizeof W_UUID);
    snprintf(W_CANARY_DIR, sizeof W_CANARY_DIR, "%s/canary", STATE);
    W_COVER = W_PRUNED = m.event_id; W_PPID = getppid();
    W_Q = dispatch_queue_create("hddscan.watch", DISPATCH_QUEUE_SERIAL);   /* stream, signal and timer: one queue, no locks */
    signal(SIGUSR1, SIG_IGN);
    dispatch_source_t sig = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0, W_Q);
    dispatch_source_set_event_handler(sig, ^{ watch_write(); }); dispatch_resume(sig);
    dispatch_source_t tick = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, W_Q);
    dispatch_source_set_timer(tick, dispatch_time(DISPATCH_TIME_NOW, (int64_t)CFG_WATCH_TICK_S * NSEC_PER_SEC), (uint64_t)CFG_WATCH_TICK_S * NSEC_PER_SEC, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(tick, ^{
        if (getppid() != W_PPID) { fprintf(stderr, "[OK] watch: parent %d is gone; exiting\n", (int)W_PPID); exit(0); }
        Meta mm; if (meta_load(&mm)) wt_prune(mm.event_id);
    });
    dispatch_resume(tick);
    fprintf(stderr, "[OK] watch: pid %d watching %s from id %llu (state %s)\n", (int)getpid(), ROOT, W_COVER, STATE);
    dispatch_async(W_Q, ^{ watch_stream_start(W_COVER); });
    dispatch_main();
}
/* For try_incremental: ask the running watcher for a snapshot and take its folders changed after `cursor`. Returns 1
 * and sets *since (where the replay starts) and *canary, or 0 with `why` (then the caller replays history itself). */
static int watch_take(const Meta *m, uint64_t *since, int *canary, size_t *taken, char *why, size_t wn) {
    char lp[PATH_MAX], rp[PATH_MAX], p[PATH_MAX]; snprintf(lp, sizeof lp, "%s/watch.lock", STATE);
    snprintf(rp, sizeof rp, "%s/watch.req", STATE); snprintf(p, sizeof p, "%s/watch.tsv", STATE);
    int fd = open(lp, O_RDONLY); if (fd < 0) { snprintf(why, wn, "no watcher has run (%s)", lp); return 0; }
    if (!flock(fd, LOCK_SH | LOCK_NB)) { close(fd); snprintf(why, wn, "no watcher running"); return 0; }
    char buf[32] = ""; ssize_t k = pread(fd, buf, sizeof buf - 1, 0); close(fd); pid_t pid = k > 0 ? (pid_t)atoi(buf) : 0;
    if (pid <= 0) { snprintf(why, wn, "watcher lock holds no pid"); return 0; }
    char nonce[64]; snprintf(nonce, sizeof nonce, "%d-%.6f", (int)getpid(), now_s());
    FILE *r = fopen(rp, "w"); if (!r) { snprintf(why, wn, "cannot write %s: %s", rp, strerror(errno)); return 0; } fprintf(r, "%s\n", nonce); fclose(r);
    if (kill(pid, SIGUSR1)) { snprintf(why, wn, "cannot signal watcher %d: %s", (int)pid, strerror(errno)); return 0; }
    double t0 = now_s(); FILE *f = NULL; char *line = NULL; size_t cap = 0;
    while (now_s() - t0 < CFG_WATCH_WAIT_S) {
        f = fopen(p, "r");
        if (f && getline(&line, &cap, f) > 0 && strstr(line, "\treq=") && !strncmp(strstr(line, "\treq=") + 5, nonce, strlen(nonce))) break;
        if (f) { fclose(f); f = NULL; }
        usleep(10 * 1000);
    }
    if (!f) { free(line); snprintf(why, wn, "watcher %d did not answer within %.0f s", (int)pid, CFG_WATCH_WAIT_S); return 0; }
    char uuid[64] = "", root[PATH_MAX] = ""; unsigned long long cover = 0, pruned = 0, upto = 0, can = 0;
    const char *u = strstr(line, "\tuuid="), *ro = strstr(line, "\troot=");
    if (u) sscanf(u + 6, "%63[^\t]", uuid);
    if (ro) sscanf(ro + 6, "%1023[^\t]", root);
    if (!u || !ro || sscanf(strstr(line, "\tcover_from="), "\tcover_from=%llu\tpruned_to=%llu\tupto=%llu\tcanary_id=%llu", &cover, &pruned, &upto, &can) != 4) {
        fclose(f); free(line); snprintf(why, wn, "malformed %s header", p); return 0;
    }
    if (strcmp(uuid, m->uuid) || strcmp(root, ROOT)) { fclose(f); free(line); snprintf(why, wn, "snapshot is for %s on %s, not %s on %s", root, uuid, ROOT, m->uuid); return 0; }
    if (cover > m->event_id || pruned > m->event_id) {
        fclose(f); free(line); snprintf(why, wn, "watcher started (%llu) or pruned (%llu) after this state's cursor %llu", cover, pruned, m->event_id); return 0;
    }
    size_t n = 0;
    while (getline(&line, &cap, f) > 0) {
        char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2) { fclose(f); free(line); snprintf(why, wn, "malformed line in %s", p); NEV = 0; return 0; }   /* EVS refills from history */
        uint64_t id = strtoull(line, NULL, 10); if (id <= m->event_id) continue;
        t2[1 + strcspn(t2 + 1, "\n")] = 0;
        if (NEV == CAPEV) { CAPEV = CAPEV ? CAPEV * 2 : 256; EVS = xrealloc(EVS, CAPEV * sizeof(Ev)); }
        EVS[NEV++] = (Ev){strdup(t2 + 1), (uint32_t)strtoul(t1 + 1, NULL, 10), 1, id}; n++;
    }
    fclose(f); free(line);
    *since = upto > m->event_id ? upto : m->event_id; *canary = can > m->event_id; *taken = n;
    return 1;
}

/* 1 = applied incrementally; 0 = caller must do a full scan (FALLBACK already printed) */
static int try_incremental(Dir **root_out, uint64_t *new_id, long *full_at) {
    Meta m;
    if (!meta_load(&m)) { snprintf(FALLBACK, sizeof FALLBACK, "no previous state in %s", STATE); return 0; }
    if (strcmp(m.root, ROOT)) { snprintf(FALLBACK, sizeof FALLBACK, "state is for %s, not %s", m.root, ROOT); return 0; }
    if (m.fda != HAS_FDA + 1) { snprintf(FALLBACK, sizeof FALLBACK, "Full Disk Access changed since the last scan (now %s)", HAS_FDA ? "yes" : "no"); return 0; }
    if (m.reclaim != O.reclaim) { snprintf(FALLBACK, sizeof FALLBACK, "state was scanned %s reclaim figures", m.reclaim ? "with" : "without"); return 0; }
    if (difftime(time(NULL), m.full_at) > O.full_every_h * 3600) { snprintf(FALLBACK, sizeof FALLBACK, "last full scan is older than --full-every %.1f h", O.full_every_h); return 0; }
    char uuid[64]; device_uuid(uuid, sizeof uuid);
    if (strcmp(uuid, m.uuid)) { snprintf(FALLBACK, sizeof FALLBACK, "device UUID changed %s -> %s (event database reset)", m.uuid, uuid); return 0; }
    uint64_t cur = FSEventsGetCurrentEventId();
    if (cur < m.event_id) { snprintf(FALLBACK, sizeof FALLBACK, "stored event id %llu is ahead of current %llu", m.event_id, cur); return 0; }
    char canary[PATH_MAX]; snprintf(canary, sizeof canary, "%s/canary", STATE);
    struct stat cs; if (stat(canary, &cs) || cs.st_dev != ROOT_DEV) { snprintf(FALLBACK, sizeof FALLBACK, "canary dir %s is not on the scanned volume", canary); return 0; }
    char last[PATH_MAX]; snprintf(last, sizeof last, "%s/last.gpscan", STATE);
    char barrier[PATH_MAX]; snprintf(barrier, sizeof barrier, "%s/barrier", STATE); mkdir(barrier, 0755);
    uint64_t since = m.event_id; int watch_canary = 0; size_t from_watch = 0; char wwhy[PATH_MAX * 2 + 128];
    double tr = now_s();
    if (watch_take(&m, &since, &watch_canary, &from_watch, wwhy, sizeof wwhy))
        fprintf(stderr, "[INFO] watcher: %zu changed folders since id %llu; replaying only since id %llu (%.2f s)\n", from_watch, m.event_id, since, now_s() - tr);
    else fprintf(stderr, "[INFO] no watcher snapshot (%s): replaying FSEvents history since id %llu\n", wwhy, m.event_id);
    fsevents_replay(since, ROOT, canary, barrier); REPLAY_S = now_s() - tr;
    if (!HIST_DONE) { snprintf(FALLBACK, sizeof FALLBACK, "FSEvents replay ended without HistoryDone"); return 0; }
    if (!MARKER_SEEN) { snprintf(FALLBACK, sizeof FALLBACK, "FSEvents barrier event not delivered within %d s", CFG_BARRIER_TIMEOUT_S); return 0; }
    int canary_seen = watch_canary; size_t keep = 0, live_drops = 0;
    const uint32_t DROPPED = kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped;
    for (size_t i = 0; i < NEV; i++) {
        uint32_t f = EVS[i].flags;
        if (path_under(EVS[i].path, canary)) { canary_seen = 1; continue; }
        if (path_under(EVS[i].path, STATE)) continue;   /* our own state writes */
        /* A drop notice stamped after `cur` (taken before the stream started) is our client queue overflowing on LIVE
           events while history replays: changes made during this run, which a full walk would race too. The next run
           replays from `cur`, so they are picked up then. */
        if ((f & DROPPED) && !(f & ~(DROPPED | kFSEventStreamEventFlagMustScanSubDirs)) && EVS[i].id > cur) { live_drops++; continue; }
        if (f & (kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagEventIdsWrapped | kFSEventStreamEventFlagRootChanged)) {
            snprintf(FALLBACK, sizeof FALLBACK, "event flags 0x%x on %s (dropped, wrapped or root changed)", f, EVS[i].path); return 0;
        }
        EVS[keep++] = EVS[i];
    }
    NEV = keep;
    if (live_drops) fprintf(stderr, "[INFO] incremental: %zu drop notice(s) for live events after this run's start id %llu "
                                    "(busy disk); changes from this run's own window are replayed by the next run\n", live_drops, cur);
    if (!canary_seen) { snprintf(FALLBACK, sizeof FALLBACK, "canary event missing: FSEvents history since id %llu was purged (silent gap)", m.event_id); return 0; }
    double tl = now_s(); Dir *root = load_tree(last); LOAD_S = now_s() - tl;
    if (!root) { snprintf(FALLBACK, sizeof FALLBACK, "could not load %s", last); return 0; }
    links_load(root);
    *new_id = cur; *full_at = m.full_at; BASE_EVENT_ID = m.event_id;
    qsort(EVS, NEV, sizeof(Ev), cmp_depth);
    char rel[PATH_MAX]; size_t applied = 0, deep = 0;
    char (*deep_rel)[PATH_MAX] = xmalloc(sizeof(*deep_rel) * (NEV ? NEV : 1));
    pthread_mutex_lock(&qlock); ACTIVE++; pthread_mutex_unlock(&qlock);   /* held through phase 1 */
    QItem *todo = xmalloc(sizeof(QItem) * (NEV ? NEV : 1)); size_t ntodo = 0;
    for (size_t i = 0; i < NEV; i++) {
        if (!rel_of(EVS[i].path, rel)) continue;
        char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", ROOT, rel);
        if (skipped_below_root(full, "/Library/CloudStorage")) continue;   /* File Provider roots */
        if (!HAS_FDA && (skipped_below_root(full, "/Library/Containers") || skipped_below_root(full, "/Library/Group Containers"))) continue;
        int is_deep = (EVS[i].flags & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount)) != 0;
        int covered = 0;
        for (size_t k = 0; k < deep; k++) { size_t n = strlen(deep_rel[k]); if (!n || (!strncmp(rel, deep_rel[k], n) && (rel[n] == 0 || rel[n] == '/'))) covered = 1; }
        if (covered) continue;
        if (is_deep) { strlcpy(deep_rel[deep++], rel, PATH_MAX); fprintf(stderr, "[WARN] %s on %s: rescanning that subtree\n",
                       EVS[i].flags & kFSEventStreamEventFlagMustScanSubDirs ? "MustScanSubDirs" : "mount change", EVS[i].path); }
        struct stat st; Dir *d = find_rel(root, rel, 0);
        if (lstat(full, &st) || !S_ISDIR(st.st_mode)) { if (d && d->parent) { note_removed(d); drop_child(d->parent, d); } applied++; continue; }
        if (!d) d = find_rel(root, rel, 1);
        if (d->queued) continue;
        d->queued = 1;
        todo[ntodo++] = (QItem){0, d, is_deep ? 3 : 2};   /* pushed only after phase 1a: find_rel above edits the tree */
        applied++;
    }
    free(deep_rel);
    pthread_mutex_lock(&qlock);   /* phase 1b: workers re-read the changed folders in parallel; wait for all of them */
    for (size_t i = 0; i < ntodo; i++) { heap_push_locked(todo[i]); ACTIVE++; REFRESH_LEFT++; }
    pthread_cond_broadcast(&qcond);
    while (REFRESH_LEFT) pthread_cond_wait(&qcond, &qlock);
    pthread_mutex_unlock(&qlock);
    free(todo);
    promote_ghosts(root);
    size_t queued = 0;   /* phase 2: walk every new folder that no event already re-read */
    pthread_mutex_lock(&qlock);
    for (size_t i = 0; i < NFRESH; i++) if (!FRESH[i]->scanned) { heap_push_locked((QItem){queue_key(FRESH[i]), FRESH[i], 1}); ACTIVE++; queued++; }
    if (--ACTIVE == 0) DONE = 1;
    pthread_cond_broadcast(&qcond); pthread_mutex_unlock(&qlock);
    fprintf(stderr, "[INFO] incremental: %zu events, %zu folders refreshed, %zu subtrees rewalked, %zu new folders walked, barrier %.2f s\n", NEV, applied, deep, queued, BARRIER_S);
    *root_out = root; return 1;
}

/* ----------------------------------------------------------------------------------- delta (write-behind) */
static void fjesc(FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; s++) { if (*s == '"' || *s == '\\') fputc('\\', f); if ((unsigned char)*s < 0x20) fprintf(f, "\\u%04x", *s); else fputc(*s, f); }
    fputc('"', f);
}
static void delta_dir(FILE *f, Dir *d, int *first, int listing) {
    char p[PATH_MAX]; dir_path(d, "", p);
    fputs(*first ? "" : ",", f); *first = 0;
    fputs("{\"path\":", f); fjesc(f, p[0] == '/' ? p + 1 : p);
    fprintf(f, ",\"bytes\":%llu,\"files\":%u,\"reclaim\":%llu", d->tot_bytes, d->tot_files, d->reclaim);
    if (listing) {
        if (d->err) { char eb[16]; fprintf(f, ",\"" CFG_ERR_ATTR "\":\"%s\"", err_name(d->err, eb, sizeof eb)); }
        fputs(",\"own\":[", f);
        for (uint32_t i = 0; i < d->nfiles; i++) { File *x = &d->files[i]; fputs(i ? ",[" : "[", f); fjesc(f, x->name); fprintf(f, ",%llu,%u]", x->size, x->mo); }
        fputs("],\"dirs\":[", f);
        for (uint32_t i = 0; i < d->ndirs; i++) fputs(i ? "," : "", f), fjesc(f, d->dirs[i]->name);
        fputc(']', f);
    }
    fputc('}', f);
}
/* --reclaim-out: one JSON header line, then one line per folder of at least CFG_RECLAIM_OUT_MIN, biggest subtrees
 * first in tree order; written to FILE.tmp, fsynced, renamed (atomic). */
static void write_reclaim_out(Dir *root, double walk_s) {
    uint64_t min = CFG_RECLAIM_OUT_MIN;
    require_free("before writing --reclaim-out");
    char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s.tmp.%d", O.reclaim_out, (int)getpid());
    FILE *f = fopen(tmp, "w"); if (!f) { perror(tmp); exit(1); }
    char ts[32]; time_t now = time(NULL); struct tm tm; gmtime_r(&now, &tm); strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);
    fprintf(f, "{\"schema\":\"hddscan-reclaim/1\",\"root\":\""); jesc_to(f, ROOT);
    fprintf(f, "\",\"measured_at\":\"%s\",\"min_bytes\":%llu,\"local_snapshots\":%s,\"errors\":%llu,\"unknown\":%llu,\"dataless\":%llu,"
               "\"nofda\":%llu,\"complete\":%s,\"walk_s\":%.2f}\n", ts, (unsigned long long)min, N_SNAPS >= 0 ? SNAP_TEXT : "null",
            G_ERRS, G_UNKNOWN, G_DATALESS, G_NOFDA, G_ERRS || G_UNKNOWN || G_NOFDA ? "false" : "true", walk_s);
    size_t cap = 1024, n = 0; Dir **stack = xmalloc(cap * sizeof *stack); stack[n++] = root; uint64_t lines = 0;
    while (n) {
        Dir *d = stack[--n]; if (d->tot_bytes < min) continue;   /* children are no bigger */
        char path[PATH_MAX], eb[16]; dir_path(d, ROOT, path);
        fputs("{\"path\":\"", f); jesc_to(f, path);
        fprintf(f, "\",\"reclaim_bytes\":%llu,\"allocated_bytes\":%llu,\"files\":%u", d->reclaim, d->tot_bytes, d->tot_files);
        if (d->err) fprintf(f, ",\"" CFG_ERR_ATTR "\":\"%s\"", err_name(d->err, eb, sizeof eb));
        fputs("}\n", f); lines++;
        for (uint32_t i = 0; i < d->ndirs; i++) { if (n == cap) { cap *= 2; stack = xrealloc(stack, cap * sizeof *stack); } stack[n++] = d->dirs[i]; }
    }
    free(stack);
    if (fflush(f) || fsync(fileno(f)) || fclose(f)) { perror(tmp); exit(1); }
    if (rename(tmp, O.reclaim_out)) { perror(O.reclaim_out); exit(1); }
    fprintf(stderr, "[OK] reclaim-out: %llu folders of at least %llu MB in %s\n", lines, (unsigned long long)(min >> 20), O.reclaim_out);
}
/* Changed folders (re-read this run, with their own listing) and every ancestor's new totals, as one JSON line:
 * enough for a reader to patch an in-memory model before the full file exists. */
static void write_delta(Dir *root, uint64_t event_id) {
    char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s.tmp", O.delta);
    FILE *f = fopen(tmp, "w"); if (!f) { perror(tmp); exit(1); }
    fprintf(f, "{\"scanner\":\"hddscan\",\"root\":"); fjesc(f, ROOT);
    fprintf(f, ",\"base_event_id\":%llu,\"event_id\":%llu,\"tree_bytes\":%llu,\"tree_files\":%u,\"changed\":[", BASE_EVENT_ID, event_id, root->tot_bytes, root->tot_files);
    int first = 1; size_t nchanged = 0;
    Dir **stack = xmalloc(sizeof(Dir *) * 1024); size_t n = 0, cap = 1024; stack[n++] = root;
    while (n) {
        Dir *d = stack[--n];
        if (d->scanned) { delta_dir(f, d, &first, 1); nchanged++; for (Dir *a = d->parent; a && !a->queued; a = a->parent) a->queued = 2; }
        for (uint32_t i = 0; i < d->ndirs; i++) { if (n == cap) { cap *= 2; stack = xrealloc(stack, cap * sizeof(Dir *)); } stack[n++] = d->dirs[i]; }
    }
    fputs("],\"ancestors\":[", f); first = 1; n = 0; stack[n++] = root;   /* queued == 2: an ancestor, totals only */
    while (n) {
        Dir *d = stack[--n];
        if (d->queued == 2 && !d->scanned) delta_dir(f, d, &first, 0);
        for (uint32_t i = 0; i < d->ndirs; i++) { if (n == cap) { cap *= 2; stack = xrealloc(stack, cap * sizeof(Dir *)); } stack[n++] = d->dirs[i]; }
    }
    free(stack);
    fputs("],\"removed\":[", f);
    for (size_t i = 0; i < NREMOVED; i++) { fputs(i ? "," : "", f); fjesc(f, REMOVED[i]); }
    fputs("]}\n", f);
    if (fflush(f) || fsync(fileno(f))) { perror(tmp); exit(1); }
    DELTA_BYTES = (size_t)ftell(f); fclose(f);
    if (rename(tmp, O.delta)) { perror(O.delta); exit(1); }
    if (O.save) {   /* journal: the delta is durable before the checkpoint (the full file) is written */
        char jp[PATH_MAX]; snprintf(jp, sizeof jp, "%s/journal.jsonl", STATE);
        FILE *in = fopen(O.delta, "r"), *j = fopen(jp, "a"); if (!in || !j) { perror(jp); exit(1); }
        char buf[1 << 16]; size_t k; while ((k = fread(buf, 1, sizeof buf, in))) fwrite(buf, 1, k, j);
        if (fflush(j) || fsync(fileno(j))) { perror(jp); exit(1); }
        fclose(j); fclose(in);
    }
    fprintf(stderr, "[INFO] delta: %zu changed folders, %zu removed, %zu bytes in %s\n", nchanged, NREMOVED, DELTA_BYTES, O.delta);
}
static void journal_checkpointed(void) {   /* the full file now holds everything the journal did */
    if (!O.save) return;
    char jp[PATH_MAX]; snprintf(jp, sizeof jp, "%s/journal.jsonl", STATE); unlink(jp);
}

/* ----------------------------------------------------------------------------------- boot (natural cold cache) */
static void boot_probe(void) {
    struct timeval bt; size_t len = sizeof bt;
    if (sysctlbyname("kern.boottime", &bt, &len, NULL, 0)) { perror("[ERROR] kern.boottime"); exit(1); }
    BOOT_EPOCH = bt.tv_sec; UPTIME_S = time(NULL) - bt.tv_sec;
    char p[PATH_MAX]; snprintf(p, sizeof p, "%s/boot.txt", STATE); long seen = 0;
    FILE *f = fopen(p, "r"); if (f) { if (fscanf(f, "%ld", &seen) != 1) seen = 0; fclose(f); }
    FIRST_SINCE_BOOT = seen != BOOT_EPOCH;   /* the first hddscan of this state dir since boot: the cache is likely cold */
    if (O.save && FIRST_SINCE_BOOT) { f = fopen(p, "w"); if (!f) { perror(p); exit(1); } fprintf(f, "%ld\n", BOOT_EPOCH); fclose(f); }
}

/* --reclaim-of FILE: what deleting this one file (or symlink, never followed) frees. Same rule as a folder's figure:
 * its private bytes, so a clone (blocks shared with another file) frees only what it alone holds, and a file with
 * other hard links frees nothing. One getattrlist, no walk. Exit 0, or 4 when the attributes could not be read. */
static int reclaim_file(const char *arg) {
    char dir[PATH_MAX], path[PATH_MAX]; strlcpy(dir, arg, sizeof dir);
    char *slash = strrchr(dir, '/'); const char *base = slash ? slash + 1 : arg;
    if (slash) { if (slash == dir) strlcpy(dir, "/", sizeof dir); else *slash = 0; } else strlcpy(dir, ".", sizeof dir);
    char rdir[PATH_MAX]; if (!realpath(dir, rdir)) { perror(dir); return 1; }
    snprintf(path, sizeof path, "%s%s%s", rdir, strcmp(rdir, "/") ? "/" : "", base);
    struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT};
    al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_FLAGS;
    al.fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_ALLOCSIZE;
    al.forkattr = ATTR_CMNEXT_PRIVATESIZE | ATTR_CMNEXT_CLONEID | ATTR_CMNEXT_CLONE_REFCNT;
    char buf[256]; double t0 = now_s();
    if (getattrlist(path, &al, buf, sizeof buf, FSOPT_NOFOLLOW | FSOPT_ATTR_CMN_EXTENDED)) { perror(path); return 4; }
    char *c = buf + 4; attribute_set_t rs; RD(rs);
    uint32_t flags = 0, nlink = 1; off_t alloc = 0, priv = -1; uint64_t cid = 0; uint32_t cref = 0;
    if (rs.commonattr & ATTR_CMN_FLAGS) RD(flags);
    if (rs.fileattr & ATTR_FILE_LINKCOUNT) RD(nlink);
    if (rs.fileattr & ATTR_FILE_ALLOCSIZE) RD(alloc);
    if (rs.forkattr & ATTR_CMNEXT_PRIVATESIZE) RD(priv);
    if (rs.forkattr & ATTR_CMNEXT_CLONEID) RD(cid);   /* unused, but it sits before cref */
    if (rs.forkattr & ATTR_CMNEXT_CLONE_REFCNT) RD(cref);
    (void)cid;
    int known = (rs.fileattr & ATTR_FILE_ALLOCSIZE) && (rs.forkattr & ATTR_CMNEXT_PRIVATESIZE);
    uint64_t reclaim = nlink > 1 ? 0 : (uint64_t)(priv >= 0 ? priv : alloc);
    int snaps = count_snapshots(path); char st[16]; snprintf(st, sizeof st, "%d", snaps);
    printf("{\"kind\":\"file\",\"path\":\""); jesc_to(stdout, path);
    printf("\",\"reclaim_bytes\":%llu,\"allocated_bytes\":%llu,\"files\":1,\"errors\":%d,\"unknown\":0,\"dataless\":%d,\"nofda\":0,"
           "\"nlink\":%u,\"clone_refs\":%u,\"local_snapshots\":%s,\"measured_at\":%ld,\"walk_s\":%.2f}\n",
           (unsigned long long)reclaim, (unsigned long long)alloc, !known, (flags & SF_DATALESS) ? 1 : 0, nlink, cref,
           snaps >= 0 ? st : "null", (long)time(NULL), now_s() - t0);
    if (fflush(stdout)) { perror("stdout"); return 1; }
    return known ? 0 : 4;
}
/* ----------------------------------------------------------------------------------- main */
static const char *RECLAIM_TEXT(const Dir *root) {
    static char b[24]; if (!O.reclaim) return "lazy";
    snprintf(b, sizeof b, "%llu", (unsigned long long)root->reclaim); return b;
}
static void usage(void) {
    fprintf(stderr,
        "usage: hddscan [options] -o <out.gpscan|-> <root>\n"
        "  -o FILE            output (gzip GrandPerspective XML; '-' = plain XML on stdout)\n"
        "  --threads auto|N   default auto: start %d, +%d while entries/s rises %.0f%%, remembered per drive\n"
        "  --priority auto|fast|slow   default auto: slow only when started in the background band (taskpolicy -b)\n"
        "  --drive auto|ssd|hdd        default auto: IOKit Medium Type; unknown = exit 2\n"
        "  --mode auto|full   default auto: FSEvents incremental from --state when valid, else a full walk\n"
        "  --state DIR        default ~/.local/state/hdd-map-af/hddscan\n"
        "  --no-save          do not update the state dir (benchmarks)\n"
        "  --full-every H     default 24: auto mode walks fully when the last full scan is older\n"
        "  --progress FILE    JSONL snapshots every second (statfs line first)\n"
        "  --min-free BYTES   default 1000000000: refuse to start or write under this much free space\n"
        "  --reclaim          measure reclaim (APFS private size, clone ids) for every folder: about 2x the walk time.\n"
        "                     Default is lazy: no reclaim= figures in the map; ask per folder with --reclaim-of\n"
        "  --no-reclaim       the default\n"
        "  --reclaim-of DIR   measure what deleting DIR would free, now, and print one JSON line; no scan file, no state\n"
        "  --reclaim-out FILE whole-root pass: measure reclaim for the whole root and write JSONL (header,\n"
        "                     then every folder of at least 64 MB) to FILE atomically. Implies --reclaim and --no-save\n"
        "                     (the saved lazy state stays valid); -o is optional and defaults to /dev/null\n"
        "  --gzip-level N     default 6 (as GrandPerspective tools use): 1 is faster and larger\n"
        "  --delta FILE       incremental runs: write the changed folders as JSON to FILE (fsynced) BEFORE the full\n"
        "                     scan file, and append it to <state>/journal.jsonl; the full file is the checkpoint\n"
        "  --watch            keep a live FSEvents watch from the --state cursor so changed-only\n"
        "                     runs replay seconds of history, not hours; answers SIGUSR1 with <state>/watch.tsv\n"
        "  --count-snapshots PATH   print the local APFS snapshot count of PATH's volume (-1 = unknown) and exit\n"
        "  --dir-timeout S    default 30: a folder that does not answer in S seconds is reported UNKNOWN and skipped\n"
        "  --fda auto|yes|no  default auto: probe Full Disk Access; without it Library/Containers and Library/Group\n"
        "                     Containers are skipped and reported UNKNOWN (opening them waits on a TCC prompt)\n"
        "  File Provider roots (Library/CloudStorage) and dataless folders are never opened; both are counted.\n",
        CFG_TUNE_START, CFG_TUNE_STEP, (CFG_TUNE_GAIN - 1) * 100);
    exit(2);
}

/* Full Disk Access without a prompt: the user TCC database is readable only with FDA, and a refusal is immediate
   (EPERM), never a consent dialog. --fda yes|no overrides (tests, or a caller that already knows). */
static void fda_probe(void) {
    if (!strcmp(O.fda, "yes") || !strcmp(O.fda, "no")) {
        HAS_FDA = !strcmp(O.fda, "yes"); snprintf(FDA_WHY, sizeof FDA_WHY, "--fda %s", O.fda);
    } else {
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/Library/Application Support/com.apple.TCC/TCC.db", getenv("HOME"));
        int fd = open(p, O_RDONLY);
        if (fd >= 0) { close(fd); HAS_FDA = 1; snprintf(FDA_WHY, sizeof FDA_WHY, "probe opened %s", p); }
        else { HAS_FDA = 0; snprintf(FDA_WHY, sizeof FDA_WHY, "probe: %s: %s", p, strerror(errno)); }
    }
    fprintf(stderr, "[FDA] full disk access: %s (%s)\n", HAS_FDA ? "yes" : "no", FDA_WHY);
}

int main(int argc, char **argv) {
    umask(077);   /* scans and state list file names: only this user may read them */
    static struct option lo[] = {{"threads", 1, 0, 't'}, {"priority", 1, 0, 'p'}, {"drive", 1, 0, 'd'}, {"mode", 1, 0, 'm'},
                                 {"state", 1, 0, 's'}, {"no-save", 0, 0, 'N'}, {"full-every", 1, 0, 'F'}, {"progress", 1, 0, 'P'},
                                 {"min-free", 1, 0, 'M'}, {"no-reclaim", 0, 0, 'R'}, {"gzip-level", 1, 0, 'Z'}, {"dir-timeout", 1, 0, 'T'}, {"fda", 1, 0, 'A'},
                                 {"count-snapshots", 1, 0, 'S'}, {"delta", 1, 0, 'D'}, {"reclaim", 0, 0, 'r'}, {"reclaim-of", 1, 0, 'X'}, {"reclaim-out", 1, 0, 'Y'}, {"watch", 0, 0, 'W'}, {"help", 0, 0, 'h'}, {0, 0, 0, 0}};
    int ch;
    while ((ch = getopt_long(argc, argv, "o:", lo, NULL)) != -1) switch (ch) {
        case 'o': O.out = optarg; break; case 't': O.threads_arg = optarg; break; case 'p': O.priority = optarg; break;
        case 'd': O.drive = optarg; break; case 'm': O.mode = optarg; break; case 's': O.state = optarg; break;
        case 'N': O.save = 0; break; case 'F': O.full_every_h = atof(optarg); break; case 'P': O.progress = optarg; break;
        case 'M': O.min_free = strtoull(optarg, NULL, 10); break; case 'R': O.reclaim = 0; break; case 'r': O.reclaim = 1; break; case 'X': O.reclaim_of = optarg; break; case 'Y': O.reclaim_out = optarg; break;
        case 'D': O.delta = optarg; break; case 'W': O.watch = 1; break;
        case 'S': printf("%d\n", count_snapshots(optarg)); return 0;
        case 'T': O.dir_timeout = atof(optarg); if (O.dir_timeout <= 0) usage(); break;
        case 'A': O.fda = optarg; if (strcmp(O.fda, "auto") && strcmp(O.fda, "yes") && strcmp(O.fda, "no")) usage(); break;
        case 'Z': O.gzip_level = atoi(optarg); if (O.gzip_level < 1 || O.gzip_level > 9) usage(); break; default: usage();
    }
    if (O.reclaim_of) {   /* per-folder measured reclaim: a full walk of DIR only, nothing written */
        if (optind != argc || O.out || O.delta) usage();
        O.reclaim = 1; O.save = 0; O.mode = "full"; O.out = "/dev/null";
    } else if (O.watch) {   /* the live FSEvents watcher: no scan, no output */
        if (optind != argc - 1 || O.out || O.delta || O.reclaim_out) usage();
    } else if (O.reclaim_out) {   /* background pass: never touch the map's lazy state (a reclaim mismatch forces a full walk) */
        if (optind != argc - 1 || O.delta) usage();
        O.reclaim = 1; O.save = 0; O.mode = "full"; if (!O.out) O.out = "/dev/null";
    } else if (optind != argc - 1 || !O.out) usage();
    if (O.reclaim_of) { struct stat fst; if (lstat(O.reclaim_of, &fst)) { perror(O.reclaim_of); return 1; }
                        if (!S_ISDIR(fst.st_mode)) return reclaim_file(O.reclaim_of); }
    const char *root_arg = O.reclaim_of ? O.reclaim_of : argv[optind];
    if (!realpath(root_arg, ROOT)) { perror(root_arg); return 1; }
    struct stat rst; if (lstat(ROOT, &rst) || !S_ISDIR(rst.st_mode)) { fprintf(stderr, "[ERROR] not a directory: %s\n", ROOT); return 1; }
    ROOT_DEV = rst.st_dev;
    fda_probe();
    if (setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_PROCESS, IOPOL_MATERIALIZE_DATALESS_FILES_OFF)) {
        perror("[ERROR] setiopolicy_np(materialize dataless off)"); return 1;
    }
    if (O.state) strlcpy(STATE, O.state, sizeof STATE); else snprintf(STATE, sizeof STATE, "%s/.local/state/hdd-map-af/hddscan", getenv("HOME"));
    char cdir[PATH_MAX + 8]; snprintf(cdir, sizeof cdir, "%s/canary", STATE);
    if (O.save) { char cmd[PATH_MAX * 2]; snprintf(cmd, sizeof cmd, "%s", STATE);
                  for (char *q = cmd + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(cmd, 0755); *q = '/'; }  /* --state parents (mkdir -p) */
                  mkdir(cmd, 0755); mkdir(cdir, 0755);
                  struct stat ss; if (stat(cdir, &ss)) { perror(cdir); return 1; }
                  char rp[PATH_MAX]; if (!realpath(STATE, rp)) { perror(STATE); return 1; } strlcpy(STATE, rp, sizeof STATE); }
    if (O.watch) { char rp[PATH_MAX]; if (!realpath(STATE, rp)) { perror(STATE); return 1; } strlcpy(STATE, rp, sizeof STATE); return watch_main(); }
    require_free("before scanning");
    boot_probe();
    size_t ncpu_len = sizeof NCPU; sysctlbyname("hw.ncpu", &NCPU, &ncpu_len, NULL, 0);

    /* drive + priority + threads */
    int ssd = !strcmp(O.drive, "ssd") ? 1 : !strcmp(O.drive, "hdd") ? 0 : !strcmp(O.drive, "auto") ? medium_is_ssd(ROOT) : -2;
    if (ssd == -2) usage();
    if (ssd < 0) { fprintf(stderr, "[ERROR] cannot tell whether %s (%s) is solid state or rotational; pass --drive ssd|hdd\n", ROOT, DRIVE_KEY); return 2; }
    if (strcmp(O.drive, "auto")) medium_is_ssd(ROOT);   /* still sets DRIVE_KEY for tune.txt */
    HDD = !ssd;
    errno = 0; int bg = getpriority(PRIO_DARWIN_PROCESS, 0);   /* 1 when the parent ran us under taskpolicy -b */
    if (bg == -1 && errno) { perror("[ERROR] getpriority PRIO_DARWIN_PROCESS"); return 1; }
    bg = bg != 0;
    if (!strcmp(O.priority, "slow")) SLOW = 1; else if (!strcmp(O.priority, "fast")) SLOW = 0; else if (!strcmp(O.priority, "auto")) SLOW = bg; else usage();
    if (SLOW && !bg && setpriority(PRIO_DARWIN_PROCESS, 0, PRIO_DARWIN_BG)) { perror("[ERROR] setpriority background"); return 1; }
    if (!SLOW && getpriority(PRIO_PROCESS, 0) > 0) fprintf(stderr, "[WARN] fast run but the process is niced (%d): started from a niced parent\n", getpriority(PRIO_PROCESS, 0));
    int remembered = tune_load();
    if (HDD) { ALLOWED = 1; FIXED_THREADS = 1; }
    else if (strcmp(O.threads_arg, "auto")) { ALLOWED = atoi(O.threads_arg); FIXED_THREADS = 1; if (ALLOWED < 1 || ALLOWED > 256) usage(); }
    else if (remembered && !SLOW) { ALLOWED = remembered; TUNE_NOTE = "climbing from the count remembered for this drive"; }
    else ALLOWED = CFG_TUNE_START;
    int fast_cap = NCPU < CFG_FAST_MAX_THREADS ? NCPU : CFG_FAST_MAX_THREADS;
    if (SLOW && ALLOWED > CFG_SLOW_MAX_THREADS) ALLOWED = CFG_SLOW_MAX_THREADS;
    if (!SLOW && !FIXED_THREADS && ALLOWED > fast_cap) ALLOWED = fast_cap;   /* a count remembered before the cap */
    int nthreads = HDD ? 1 : FIXED_THREADS ? ALLOWED : (SLOW ? CFG_SLOW_MAX_THREADS : fast_cap);

    pthread_t snap_th; if (pthread_create(&snap_th, NULL, snapshot_thread, NULL)) { perror("pthread_create"); return 1; }
    UNIT_BYTES = xcalloc(CFG_MAX_UNITS, 8); UNIT_DIR = xcalloc(CFG_MAX_UNITS, sizeof(Dir *));
    T0 = now_s();
    if (O.progress) {
        PROGRESS = fopen(O.progress, "w"); if (!PROGRESS) { perror(O.progress); return 1; }
        owner_only(PROGRESS, O.progress);
        struct statfs sf; statfs(ROOT, &sf);
        fprintf(PROGRESS, "{\"t\":0.0,\"volume_bytes\":%llu,\"free_bytes\":%llu,\"used_bytes\":%llu}\n", (unsigned long long)sf.f_blocks * sf.f_bsize,
                (unsigned long long)sf.f_bavail * sf.f_bsize, (unsigned long long)(sf.f_blocks - sf.f_bfree) * sf.f_bsize);
        fflush(PROGRESS);
    }
    if (nthreads > MAX_SLOTS) nthreads = MAX_SLOTS;
    NSLOTS = nthreads;
    for (int i = 0; i < nthreads; i++) if (pthread_create(&TH[i], NULL, worker, (void *)(intptr_t)i)) { perror("pthread_create"); return 1; }

    Dir *root = NULL; uint64_t event_id = FSEventsGetCurrentEventId(); long full_at = time(NULL); int incremental = 0;
    char lastp[PATH_MAX]; snprintf(lastp, sizeof lastp, "%s/last.gpscan", STATE);
    if (strcmp(O.mode, "auto") && strcmp(O.mode, "full")) usage();
    /* The controller (hang watchdog, tuning, progress) starts BEFORE the incremental refresh, so a folder that hangs
       while phase 1 re-reads it is still caught. */
    pthread_t ctl; pthread_create(&ctl, NULL, controller, NULL);
    if (!strcmp(O.mode, "auto")) {
        incremental = try_incremental(&root, &event_id, &full_at);
        if (!incremental) fprintf(stderr, "[FALLBACK] full rescan: %s\n", FALLBACK);
    }
    if (incremental) {
        MODE_DONE = "incremental"; FIXED_THREADS = 1; MODE_DECIDED = 1;
    } else {
        STREAM_DONE = PROGRESS != NULL; MODE_DECIDED = 1;
        root = dir_new("", NULL);
        root->cr = (uint32_t)rst.st_birthtimespec.tv_sec; root->mo = (uint32_t)rst.st_mtimespec.tv_sec; root->ac = (uint32_t)rst.st_atimespec.tv_sec;
        root->prior = O.reclaim_of ? NULL : load_prior(lastp);   /* the volume's prior names other folders */
        root->budget = root->prior ? root->prior->size : 0;
        pthread_mutex_lock(&qlock); ACTIVE = 1; heap_push_locked((QItem){1e30, root, 1}); pthread_cond_broadcast(&qcond); pthread_mutex_unlock(&qlock);
    }
    pthread_join(ctl, NULL);   /* the controller replaces stuck workers, so join it first, then the current slots */
    for (int i = 0; i < nthreads; i++) pthread_join(TH[i], NULL);
    swap_abandoned();
    double walk_s = now_s() - T0;
    if (!FIXED_THREADS && !HDD && TUNED_BEST && !strcmp(TUNE_NOTE, "plateau")) tune_save(TUNED_BEST);   /* only a real plateau is remembered */
    progress_line(walk_s, 1);
    pthread_join(snap_th, NULL);
    if (N_SNAPS >= 0) snprintf(SNAP_TEXT, sizeof SNAP_TEXT, "%d", N_SNAPS);
    if (N_SNAPS > 0) fprintf(stderr, "[WARN] %d local APFS snapshot(s) on this volume: reclaim figures overstate what deleting frees until they are thinned\n", N_SNAPS);
    else if (N_SNAPS < 0) fprintf(stderr, "[WARN] could not count local snapshots (diskutil failed): reclaim figures may overstate\n");
    double t1 = now_s(); compute_totals(root); TOTALS_S = now_s() - t1;
    if (O.reclaim_out) write_reclaim_out(root, walk_s);
    if (O.reclaim_of) {
        printf("{\"kind\":\"folder\",\"path\":\""); jesc_to(stdout, ROOT);
        printf("\",\"reclaim_bytes\":%llu,\"allocated_bytes\":%llu,\"files\":%llu,\"errors\":%llu,\"unknown\":%llu,\"dataless\":%llu,"
               "\"nofda\":%llu,\"local_snapshots\":%s,\"measured_at\":%ld,\"walk_s\":%.2f}\n",
               root->reclaim, root->tot_bytes, (unsigned long long)root->tot_files, G_ERRS, G_UNKNOWN, G_DATALESS, G_NOFDA,
               N_SNAPS >= 0 ? SNAP_TEXT : "null", (long)time(NULL), walk_s);
        if (fflush(stdout)) { perror("stdout"); return 1; }
        return G_ERRS || G_UNKNOWN || G_NOFDA ? 4 : 0;   /* 4: a figure that left something unread is a lower bound */
    }
    SCAN_EVENT_ID = event_id;
    if (O.delta && incremental) { t1 = now_s(); write_delta(root, event_id); DELTA_S = now_s() - t1; DELTA_AT_S = now_s() - T0; }
    else if (O.delta) fprintf(stderr, "[INFO] no delta: this run walked everything (%s); use the full file\n", FALLBACK[0] ? FALLBACK : "--mode full");
    t1 = now_s(); write_scan(O.out, root, strcmp(O.out, "-") != 0); EMIT_S = now_s() - t1; FILE_AT_S = now_s() - T0;
    t1 = now_s(); save_state(strcmp(O.out, "-") ? O.out : NULL, root, event_id, full_at); SAVE_S = now_s() - t1;
    journal_checkpointed();
    fprintf(stderr, "files=%llu bytes=%llu tree_bytes=%llu tree_files=%llu skipped_hardlink_bytes=%llu dirs=%llu errors=%llu dataless=%llu fileprovider=%llu unknown=%llu nofda=%llu "
                    "snapshots=%s reclaim=%s threads=%d tune=\"%s\" mode=%s drive=%s priority=%s walk_s=%.2f load_s=%.2f replay_s=%.2f totals_s=%.2f delta_s=%.2f emit_s=%.2f save_s=%.2f t_delta_s=%.2f t_file_s=%.2f delta_bytes=%zu uptime_s=%ld first_since_boot=%d\n",
            G_FILES, G_BYTES, root->tot_bytes, (unsigned long long)root->tot_files, G_DUP_BYTES, G_DIRS, G_ERRS, G_DATALESS, G_FILEPROVIDER, G_UNKNOWN, G_NOFDA, SNAP_TEXT, RECLAIM_TEXT(root), ALLOWED, TUNE_NOTE,
            MODE_DONE, HDD ? "hdd" : "ssd", SLOW ? "slow" : "fast", walk_s, LOAD_S, REPLAY_S, TOTALS_S, DELTA_S, EMIT_S, SAVE_S, DELTA_AT_S, FILE_AT_S, DELTA_BYTES, UPTIME_S, FIRST_SINCE_BOOT);
    if (N_WARN > CFG_WARN_LIMIT) fprintf(stderr, "[WARN] %d more unreadable entries not listed\n", N_WARN - CFG_WARN_LIMIT);
    return 0;
}
