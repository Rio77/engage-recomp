// RomFS image layout (romfs_build.h). Layout as the game's own image: a 0x50-byte header, file data
// from 0x200 (each file 16-byte aligned), then the directory hash table, directory entries, file hash table and file
// entries. The image itself is never written: runtime/services/fs.c serves it from this layout and the files. Entries are found by hash (the game's RomFS code walks the tables itself), so the order inside them only
// has to be consistent: directories and files are sorted by name, children before siblings' children.
#include "romfs_build.h"

#include "platform.h"  // (Windows: POSIX mkdir)

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif
#ifdef _WIN32
#include <windows.h>
#endif

#define EMPTY 0xFFFFFFFFu
#ifdef _WIN32
#define ROMFS_CACHE_VERSION 2u
#else
#define ROMFS_CACHE_VERSION 1u
#endif

#ifdef _WIN32
// The MinGW dirent implementation is limited to MAX_PATH even when Win32
// long paths are enabled. Use extended UTF-16 paths for RomFS enumeration and reads.
static wchar_t *romfs_windows_path(const char *path) {
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (count <= 0) return NULL;
    wchar_t *input = calloc((size_t)count, sizeof *input);
    if (!input) return NULL;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, input, count)) {
        free(input);
        return NULL;
    }
    DWORD full_length = GetFullPathNameW(input, 0, NULL, NULL);
    wchar_t *full = full_length ? calloc(full_length, sizeof *full) : NULL;
    DWORD written = full ? GetFullPathNameW(input, full_length, full, NULL) : 0;
    free(input);
    if (!written || written >= full_length) {
        free(full);
        return NULL;
    }
    if (wcsncmp(full, L"\\\\?\\", 4) == 0) return full;
    bool unc = full[0] == L'\\' && full[1] == L'\\';
    const wchar_t *prefix = unc ? L"\\\\?\\UNC\\" : L"\\\\?\\";
    wchar_t *extended = calloc((size_t)full_length + 8, sizeof *extended);
    if (extended) {
        wcscpy(extended, prefix);
        wcscat(extended, full + (unc ? 2 : 0));
    }
    free(full);
    return extended;
}
#endif

int romfs_open_source(const char *path) {
#ifdef _WIN32
    wchar_t *wide = romfs_windows_path(path);
    if (!wide) { errno = EINVAL; return -1; }
    int fd = _wopen(wide, O_RDONLY | O_BINARY);
    free(wide);
    return fd;
#else
    return open(path, O_RDONLY);
#endif
}

typedef struct Dir Dir;
typedef struct {
    char *name, *path;
    uint64_t size, data_off;
    uint32_t off;  // entry offset in the file table
    uint32_t sib;  // next sibling entry offset in the file table (or EMPTY)
    Dir *parent;
} File;
struct Dir {
    char *name, *path;
    Dir *parent;
    Dir **dirs;
    File **files;
    int ndirs, nfiles;
    uint32_t off;  // entry offset in the directory table
    uint32_t sib;  // next sibling entry offset in the directory table (or EMPTY)
};

static int by_name_dir(const void *a, const void *b) { return strcmp((*(Dir *const *)a)->name, (*(Dir *const *)b)->name); }
static int by_name_file(const void *a, const void *b) { return strcmp((*(File *const *)a)->name, (*(File *const *)b)->name); }

static Dir *scan(const char *path, const char *name, Dir *parent, int depth) {
    if (depth > 32) return NULL;
#ifdef _WIN32
    size_t pattern_size = strlen(path) + 3;
    char *pattern = malloc(pattern_size);
    if (!pattern) return NULL;
    snprintf(pattern, pattern_size, "%s/*", path);
    wchar_t *wide = romfs_windows_path(pattern);
    free(pattern);
    if (!wide) return NULL;
    WIN32_FIND_DATAW data;
    HANDLE search = FindFirstFileW(wide, &data);
    free(wide);
    if (search == INVALID_HANDLE_VALUE) return NULL;
#else
    DIR *d = opendir(path);
    if (!d) return NULL;
#endif
    Dir *dir = calloc(1, sizeof *dir);
    dir->name = strdup(name), dir->path = strdup(path), dir->parent = parent;
    int cd = 0, cf = 0;
#ifdef _WIN32
    do {
        if (data.cFileName[0] == L'.' || (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        char filename[4 * MAX_PATH];
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, data.cFileName, -1,
                                 filename, sizeof filename, NULL, NULL)) continue;
        bool directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        uint64_t size = ((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow;
#else
    int dfd = dirfd(d);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;  // (".", "..", and hidden files such as .DS_Store aren't the game's)
        struct stat st;
        if (fstatat(dfd, e->d_name, &st, 0) != 0) continue;
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) continue;
        const char *filename = e->d_name;
        bool directory = S_ISDIR(st.st_mode);
        uint64_t size = (uint64_t)st.st_size;
#endif
        size_t n = strlen(path) + strlen(filename) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", path, filename);
        if (directory) {
            Dir *c = scan(p, filename, dir, depth + 1);
            free(p);
            if (!c) continue;
            if (dir->ndirs == cd) dir->dirs = realloc(dir->dirs, sizeof *dir->dirs * (cd = cd ? cd * 2 : 8));
            dir->dirs[dir->ndirs++] = c;
        } else {
            File *f = calloc(1, sizeof *f);
            f->name = strdup(filename), f->path = p, f->size = size, f->parent = dir;
            if (dir->nfiles == cf) dir->files = realloc(dir->files, sizeof *dir->files * (cf = cf ? cf * 2 : 16));
            dir->files[dir->nfiles++] = f;
        }
#ifdef _WIN32
    } while (FindNextFileW(search, &data));
    FindClose(search);
#else
    }
    closedir(d);
#endif
    if (dir->ndirs) qsort(dir->dirs, dir->ndirs, sizeof *dir->dirs, by_name_dir);
    if (dir->nfiles) qsort(dir->files, dir->nfiles, sizeof *dir->files, by_name_file);
    return dir;
}

static void free_tree(Dir *d) {
    if (!d) return;
    for (int i = 0; i < d->ndirs; i++) free_tree(d->dirs[i]);
    for (int i = 0; i < d->nfiles; i++) free(d->files[i]->name), free(d->files[i]->path), free(d->files[i]);
    free(d->dirs), free(d->files), free(d->name), free(d->path), free(d);
}

// flat lists, in table order
typedef struct { Dir **dirs; File **files; int nd, nf, cd, cf; } Lists;
static void flatten(Dir *d, Lists *l) {
    for (int i = 0; i < d->nfiles; i++) {
        if (l->nf == l->cf) l->files = realloc(l->files, sizeof *l->files * (l->cf = l->cf ? l->cf * 2 : 256));
        l->files[l->nf++] = d->files[i];
    }
    for (int i = 0; i < d->ndirs; i++) {
        if (l->nd == l->cd) l->dirs = realloc(l->dirs, sizeof *l->dirs * (l->cd = l->cd ? l->cd * 2 : 64));
        l->dirs[l->nd++] = d->dirs[i];
    }
    for (int i = 0; i < d->ndirs; i++) flatten(d->dirs[i], l);
}

// the RomFS name hash and bucket count (as the game's RomFS code computes them)
static uint32_t name_hash(uint32_t parent, const char *name) {
    uint32_t h = parent ^ 123456789u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) h = ((h >> 5) | (h << 27)) ^ *p;
    return h;
}
static uint32_t bucket_count(uint32_t n) {
    if (n < 3) return 3;
    if (n < 19) return n | 1;
    uint32_t c = n;
    while (c % 2 == 0 || c % 3 == 0 || c % 5 == 0 || c % 7 == 0 || c % 11 == 0 || c % 13 == 0 || c % 17 == 0) c++;
    return c;
}

static uint32_t align4(uint32_t x) { return (x + 3) & ~3u; }
static uint64_t align16(uint64_t x) { return (x + 15) & ~15ull; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

uint64_t romfs_dir_bytes(const char *dir) {
    Dir *t = scan(dir, "", NULL, 0);
    if (!t) return 0;
    Lists l = {0};
    flatten(t, &l);
    uint64_t n = 0;
    for (int i = 0; i < l.nf; i++) n += l.files[i]->size;
    free(l.dirs), free(l.files);
    free_tree(t);
    return n;
}

bool romfs_layout(const char *dir, RomfsLayout *out, char *why, size_t why_size) {
    #define FAIL(...) do { if (why) snprintf(why, why_size, __VA_ARGS__); goto fail; } while (0)
    bool ok = false;
    uint8_t *dtab = NULL, *ftab = NULL;
    uint32_t *dbuckets = NULL, *fbuckets = NULL;
    Lists l = {0};
    memset(out, 0, sizeof *out);
    Dir *root = scan(dir, "", NULL, 0);
    if (!root) FAIL("can't read %s", dir);
    // table order: root, then each directory's subdirectories as flatten() lists them; files likewise
    if (l.nd == l.cd) l.dirs = realloc(l.dirs, sizeof *l.dirs * (l.cd = 64));
    l.dirs[l.nd++] = root;
    flatten(root, &l);
    if (!l.nf) FAIL("no files in %s", dir);

    // entry offsets
    uint32_t dsize = 0, fsize = 0;
    for (int i = 0; i < l.nd; i++) l.dirs[i]->off = dsize, dsize += 0x18 + align4((uint32_t)strlen(l.dirs[i]->name));
    for (int i = 0; i < l.nf; i++) l.files[i]->off = fsize, fsize += 0x20 + align4((uint32_t)strlen(l.files[i]->name));
    // O(N) sibling offsets (each parent's dirs[] and files[] are already sorted)
    root->sib = EMPTY;
    for (int i = 0; i < l.nd; i++) {
        Dir *d = l.dirs[i];
        for (int k = 0; k < d->ndirs; k++) d->dirs[k]->sib = k + 1 < d->ndirs ? d->dirs[k + 1]->off : EMPTY;
        for (int k = 0; k < d->nfiles; k++) d->files[k]->sib = k + 1 < d->nfiles ? d->files[k + 1]->off : EMPTY;
    }
    // file data offsets (relative to the data start), each 16-byte aligned
    uint64_t data = 0;
    for (int i = 0; i < l.nf; i++) {
        data = align16(data);
        l.files[i]->data_off = data;
        data += l.files[i]->size;
    }

    uint32_t nbd = bucket_count((uint32_t)l.nd), nbf = bucket_count((uint32_t)l.nf);
    dbuckets = malloc(4 * nbd), fbuckets = malloc(4 * nbf);
    for (uint32_t i = 0; i < nbd; i++) dbuckets[i] = EMPTY;
    for (uint32_t i = 0; i < nbf; i++) fbuckets[i] = EMPTY;
    dtab = calloc(1, dsize), ftab = calloc(1, fsize);
    for (int i = 0; i < l.nd; i++) {
        Dir *d = l.dirs[i];
        uint8_t *e = dtab + d->off;
        uint32_t parent = d->parent ? d->parent->off : 0, nl = (uint32_t)strlen(d->name);
        uint32_t sib = d->sib;
        uint32_t h = name_hash(parent, d->name) % nbd;
        put32(e, parent);
        put32(e + 4, sib);
        put32(e + 8, d->ndirs ? d->dirs[0]->off : EMPTY);
        put32(e + 12, d->nfiles ? d->files[0]->off : EMPTY);
        put32(e + 16, dbuckets[h]);
        put32(e + 20, nl);
        memcpy(e + 0x18, d->name, nl);
        dbuckets[h] = d->off;
    }
    for (int i = 0; i < l.nf; i++) {
        File *f = l.files[i];
        uint8_t *e = ftab + f->off;
        uint32_t nl = (uint32_t)strlen(f->name), sib = f->sib;
        uint32_t h = name_hash(f->parent->off, f->name) % nbf;
        put32(e, f->parent->off);
        put32(e + 4, sib);
        put64(e + 8, f->data_off);
        put64(e + 16, f->size);
        put32(e + 24, fbuckets[h]);
        put32(e + 28, nl);
        memcpy(e + 0x20, f->name, nl);
        fbuckets[h] = f->off;
    }

    // header: tables after the file data (4-byte aligned)
    uint64_t dhash_off = (ROMFS_DATA_START + data + 3) & ~3ull;
    uint64_t dmeta_off = dhash_off + 4ull * nbd, fhash_off = dmeta_off + dsize, fmeta_off = fhash_off + 4ull * nbf;
    uint64_t hv[10] = {0x50, dhash_off, 4ull * nbd, dmeta_off, dsize, fhash_off, 4ull * nbf, fmeta_off, fsize, ROMFS_DATA_START};
    memcpy(out->header, hv, sizeof hv);
    // the tables, one blob from dhash_off: dir hash, dir entries, file hash, file entries
    out->tables_off = dhash_off;
    out->tables_size = fmeta_off + fsize - dhash_off;
    out->tables = malloc(out->tables_size);
    memcpy(out->tables, dbuckets, 4ull * nbd);
    memcpy(out->tables + (dmeta_off - dhash_off), dtab, dsize);
    memcpy(out->tables + (fhash_off - dhash_off), fbuckets, 4ull * nbf);
    memcpy(out->tables + (fmeta_off - dhash_off), ftab, fsize);
    out->size = fmeta_off + fsize;
    out->files = malloc(sizeof *out->files * l.nf);
    out->nfiles = l.nf;
    for (int i = 0; i < l.nf; i++)  // (in data order: sorted by start)
        out->files[i] = (RomfsLayoutFile){ROMFS_DATA_START + l.files[i]->data_off, l.files[i]->size, strdup(l.files[i]->path)};
    ok = true;
fail:
    free(dtab), free(ftab), free(dbuckets), free(fbuckets), free(l.dirs), free(l.files);
    free_tree(root);
    return ok;
    #undef FAIL
}

void romfs_layout_free(RomfsLayout *l) {
    if (l->path_slab) free(l->path_slab);
    else for (int i = 0; i < l->nfiles; i++) free(l->files[i].path);
    free(l->files), free(l->tables);
    memset(l, 0, sizeof *l);
}

typedef struct {
    int64_t mtime_sec;
    int64_t mtime_nsec;
    uint64_t size;
    uint64_t ino;
} RomfsStampEntry;

typedef struct {
    char magic[8];  // "ROMLAYT1"
    uint32_t version;
    uint32_t nfiles;
    uint32_t dir_len;
    uint32_t reserved;
    uint64_t tables_off;
    uint64_t tables_size;
    uint64_t image_size;
    uint64_t slab_bytes;
    RomfsStampEntry stamps[4];  // dir, dir/Data, dir/StreamingAssets, install_id_path
    uint8_t install_id[32];
    uint8_t header[ROMFS_DATA_START];
} RomfsCacheHeader;

typedef struct {
    uint64_t start;
    uint64_t size;
    uint64_t path_off;
} RomfsCacheFile;

static void fill_stamp_stat(const char *path, RomfsStampEntry *e) {
    memset(e, 0, sizeof *e);
    struct stat sb;
    if (!path || !*path || stat(path, &sb) != 0) return;
    e->mtime_sec = (int64_t)sb.st_mtime;
#if defined(__linux__)
    e->mtime_nsec = (int64_t)sb.st_mtim.tv_nsec;
#elif defined(__APPLE__)
    e->mtime_nsec = (int64_t)sb.st_mtimespec.tv_nsec;
#endif
    e->size = (uint64_t)sb.st_size;
    e->ino = (uint64_t)sb.st_ino;
}

static void build_romfs_stamp(const char *dir, const char *install_id_path,
                              RomfsStampEntry stamps[4], uint8_t install_id[32]) {
    char sub[1200];
    fill_stamp_stat(dir, &stamps[0]);
    snprintf(sub, sizeof sub, "%s/Data", dir);
    fill_stamp_stat(sub, &stamps[1]);
    snprintf(sub, sizeof sub, "%s/StreamingAssets", dir);
    fill_stamp_stat(sub, &stamps[2]);
    fill_stamp_stat(install_id_path, &stamps[3]);
    memset(install_id, 0, 32);
    if (install_id_path && *install_id_path) {
        FILE *f = fopen(install_id_path, "rb");
        if (f) { size_t r = fread(install_id, 1, 32, f); (void)r; fclose(f); }
    }
}

static bool try_load_romfs_cache(const char *dir, const char *cache_path, const char *install_id_path,
                                 RomfsLayout *out) {
    if (!cache_path || !*cache_path) return false;
    FILE *f = fopen(cache_path, "rb");
    if (!f) return false;
    RomfsCacheHeader hdr;
    if (fread(&hdr, sizeof hdr, 1, f) != 1 || memcmp(hdr.magic, "ROMLAYT1", 8) != 0 ||
        hdr.version != ROMFS_CACHE_VERSION) {
        fclose(f);
        return false;
    }
    size_t dlen = strlen(dir);
    if (hdr.dir_len != dlen || hdr.nfiles == 0 || hdr.tables_size == 0 || hdr.slab_bytes == 0 ||
        hdr.tables_size > (256ull << 20) || hdr.slab_bytes > (256ull << 20) || hdr.nfiles > 2000000u) {
        fclose(f);
        return false;
    }
    char *stored_dir = malloc(dlen + 1);
    if (!stored_dir || fread(stored_dir, 1, dlen, f) != dlen || memcmp(stored_dir, dir, dlen) != 0) {
        free(stored_dir);
        fclose(f);
        return false;
    }
    free(stored_dir);
    RomfsStampEntry cur_stamps[4];
    uint8_t cur_id[32];
    build_romfs_stamp(dir, install_id_path, cur_stamps, cur_id);
    if (memcmp(hdr.stamps, cur_stamps, sizeof cur_stamps) != 0 || memcmp(hdr.install_id, cur_id, 32) != 0) {
        fclose(f);
        return false;
    }
    memset(out, 0, sizeof *out);
    memcpy(out->header, hdr.header, ROMFS_DATA_START);
    out->tables_off = hdr.tables_off;
    out->tables_size = hdr.tables_size;
    out->size = hdr.image_size;
    out->nfiles = (int)hdr.nfiles;
    out->tables = malloc(hdr.tables_size);
    out->path_slab = malloc(hdr.slab_bytes);
    out->files = calloc(hdr.nfiles, sizeof *out->files);
    RomfsCacheFile *recs = malloc((size_t)hdr.nfiles * sizeof *recs);
    if (!out->tables || !out->path_slab || !out->files || !recs) {
        free(recs); romfs_layout_free(out); fclose(f); return false;
    }
    if (fread(out->tables, 1, hdr.tables_size, f) != hdr.tables_size ||
        fread(out->path_slab, 1, hdr.slab_bytes, f) != hdr.slab_bytes ||
        fread(recs, sizeof *recs, hdr.nfiles, f) != hdr.nfiles) {
        free(recs); romfs_layout_free(out); fclose(f); return false;
    }
    fclose(f);
    for (uint32_t i = 0; i < hdr.nfiles; i++) {
        if (recs[i].path_off >= hdr.slab_bytes) {
            free(recs); romfs_layout_free(out); return false;
        }
        out->files[i].start = recs[i].start;
        out->files[i].size = recs[i].size;
        out->files[i].path = out->path_slab + recs[i].path_off;
    }
    out->path_slab[hdr.slab_bytes - 1] = 0;
    free(recs);
    return true;
}

static void save_romfs_cache(const char *dir, const char *cache_path, const char *install_id_path,
                             const RomfsLayout *in) {
    if (!cache_path || !*cache_path || in->nfiles <= 0) return;
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s.tmp.%d", cache_path, (int)getpid());
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    uint64_t slab_bytes = 0;
    for (int i = 0; i < in->nfiles; i++) slab_bytes += strlen(in->files[i].path) + 1;
    RomfsCacheHeader hdr;
    memset(&hdr, 0, sizeof hdr);
    memcpy(hdr.magic, "ROMLAYT1", 8);
    hdr.version = ROMFS_CACHE_VERSION;
    hdr.nfiles = (uint32_t)in->nfiles;
    hdr.dir_len = (uint32_t)strlen(dir);
    hdr.tables_off = in->tables_off;
    hdr.tables_size = in->tables_size;
    hdr.image_size = in->size;
    hdr.slab_bytes = slab_bytes;
    build_romfs_stamp(dir, install_id_path, hdr.stamps, hdr.install_id);
    memcpy(hdr.header, in->header, ROMFS_DATA_START);
    RomfsCacheFile *recs = malloc((size_t)in->nfiles * sizeof *recs);
    char *slab = malloc(slab_bytes);
    if (!recs || !slab) { free(recs); free(slab); fclose(f); remove(tmp); return; }
    uint64_t off = 0;
    for (int i = 0; i < in->nfiles; i++) {
        size_t len = strlen(in->files[i].path) + 1;
        memcpy(slab + off, in->files[i].path, len);
        recs[i].start = in->files[i].start;
        recs[i].size = in->files[i].size;
        recs[i].path_off = off;
        off += len;
    }
    bool ok = fwrite(&hdr, sizeof hdr, 1, f) == 1 &&
              fwrite(dir, 1, hdr.dir_len, f) == hdr.dir_len &&
              fwrite(in->tables, 1, in->tables_size, f) == in->tables_size &&
              fwrite(slab, 1, slab_bytes, f) == slab_bytes &&
              fwrite(recs, sizeof *recs, (size_t)in->nfiles, f) == (size_t)in->nfiles &&
              fflush(f) == 0;
    fclose(f);
    free(recs);
    free(slab);
#ifdef _WIN32
    if (!ok || !MoveFileExA(tmp, cache_path, MOVEFILE_REPLACE_EXISTING)) remove(tmp);
#else
    if (!ok || rename(tmp, cache_path) != 0) remove(tmp);
#endif
}

bool romfs_layout_cached(const char *dir, const char *cache_path, const char *install_id_path,
                         RomfsLayout *out, char *why, size_t why_size) {
    if (try_load_romfs_cache(dir, cache_path, install_id_path, out)) return true;
    if (!romfs_layout(dir, out, why, why_size)) return false;
    save_romfs_cache(dir, cache_path, install_id_path, out);
    return true;
}

// ------------------------------------------------------------------ copying the player's folder
static bool copy_file(const char *src, const char *dst, uint64_t size, uint64_t *done, uint64_t total,
                      void (*progress)(uint64_t, uint64_t)) {
    remove(dst);
#ifdef __APPLE__
    if (clonefile(src, dst, 0) == 0) goto linked;  // (APFS: a copy-on-write clone, instant)
#endif
#ifdef _WIN32
    if (CreateHardLinkA(dst, src, NULL)) goto linked;  // (same NTFS volume: a hard link)
#else
    if (link(src, dst) == 0) goto linked;  // (same volume: a hard link)
#endif
    {
        FILE *in = fopen(src, "rb"), *out = in ? fopen(dst, "wb") : NULL;
        bool ok = in && out;
        static uint8_t buf[1 << 20];
        while (ok) {
            size_t n = fread(buf, 1, sizeof buf, in);
            if (!n) break;
            if (fwrite(buf, 1, n, out) != n) ok = false;
            *done += n;
            if (progress) progress(*done, total);
        }
        if (in) fclose(in);
        if (out && fclose(out) != 0) ok = false;
        return ok;
    }
linked:
    *done += size;
    if (progress) progress(*done, total);
    return true;
}

static bool copy_dir(Dir *d, const char *dst, uint64_t *done, uint64_t total, void (*progress)(uint64_t, uint64_t)) {
    mkdir(dst, 0755);
    for (int i = 0; i < d->nfiles; i++) {
        size_t n = strlen(dst) + strlen(d->files[i]->name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", dst, d->files[i]->name);
        bool ok = copy_file(d->files[i]->path, p, d->files[i]->size, done, total, progress);
        free(p);
        if (!ok) return false;
    }
    for (int i = 0; i < d->ndirs; i++) {
        size_t n = strlen(dst) + strlen(d->dirs[i]->name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", dst, d->dirs[i]->name);
        bool ok = copy_dir(d->dirs[i], p, done, total, progress);
        free(p);
        if (!ok) return false;
    }
    return true;
}

bool romfs_copy_tree(const char *src, const char *dst, void (*progress)(uint64_t, uint64_t)) {
    Dir *t = scan(src, "", NULL, 0);
    if (!t) return false;
    Lists l = {0};
    flatten(t, &l);
    uint64_t total = 0, done = 0;
    for (int i = 0; i < l.nf; i++) total += l.files[i]->size;
    bool ok = copy_dir(t, dst, &done, total, progress);
    free(l.dirs), free(l.files);
    free_tree(t);
    return ok;
}
