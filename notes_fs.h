#ifndef NOTES_FS_H
#define NOTES_FS_H

// ============================================================================
// notes_fs.h — Notes storage on the SD card (docs/notes-app.md §2).
//
// FatFs only: no LVGL, no hardware. Host-tested against the REAL FatFs on a
// RAM disk by tools/notes_host/run_tests.sh, so rename / unlink / LFN / the
// vendored creation-date fields behave exactly as on the device.
//
// Every function assumes the volume is already mounted (the app mounts once
// for its session, like Photos). Paths are absolute: "/notes", "/notes/Life".
//
//   /notes                 the root; created on entry and on a fresh card
//   /notes/<folder>/...    folders are real directories, any depth
//   /notes/Archive/...     archived items, mirroring where they came from
//   /notes/.notes          one byte: the picker's sort mode
//
// Saving is crash-safe (§2.4):
//   1. write "<final>.part", close            crash -> partial .part, DELETED
//   2. rename .part -> "<final>.done"         complete from here on
//   3. unlink the old file (old title's name)
//   4. rename .done -> "<final>"              crash in 2-4 -> .done PROMOTED
// notes_fs_list() runs the recovery for the folder it lists. The one leftover
// a crash can cause is a duplicate: a crash between 2 and 3 while the title
// is changing leaves the old-title file next to the new one. Nothing is lost.
//
// Large buffers live on the heap (an nfs_scratch_t per call), never the stack:
// a FIL alone carries a 512-byte sector buffer, and the core stacks are 8 KB.
// ============================================================================

#include "ff.h"
#include "notes_model.h"

// Called once per directory entry in every walk (list, count, recover, delete,
// archive merge), so a big folder can't outlast the device's 2 s watchdog. The
// app defines it as watchdog_update() before including this file; the host
// test leaves it empty.
#ifndef NOTES_FS_TICK
#define NOTES_FS_TICK() ((void)0)
#endif

#define NOTES_ROOT          "/notes"
#define NOTES_ARCHIVE_NAME  "Archive"
#define NOTES_ARCHIVE       NOTES_ROOT "/" NOTES_ARCHIVE_NAME
#define NOTES_PREFS_PATH    NOTES_ROOT "/.notes"
#define NOTES_PATH_MAX      320
#define NOTES_HEAD_BYTES    160    // read per note for the picker: title + @ line
#define NOTES_TITLE_SHOWN   96     // title bytes kept per card (it clips far sooner)
#define NOTES_MAX_ENTRIES   512    // per folder
#define NOTES_MAX_DEPTH     8      // folder nesting walked by delete / archive merge
#define NOTES_PART_EXT      ".part"
#define NOTES_DONE_EXT      ".done"

typedef struct {
    FILINFO fi, fi2;
    FIL     f;
    char    a[NOTES_PATH_MAX], b[NOTES_PATH_MAX], c[NOTES_PATH_MAX];
    char    stem[FF_MAX_LFN + 1];
    char    name[FF_MAX_LFN + 1];
    char    head[NOTES_HEAD_BYTES];
    char    title[NOTES_TITLE_SHOWN + 1];
} nfs_scratch_t;

static bool nfs_join(char *out, const char *dir, const char *name) {
    int n = snprintf(out, NOTES_PATH_MAX, "%s/%s", dir, name);
    return n > 0 && n < NOTES_PATH_MAX;
}

static bool nfs_join_ext(char *out, const char *dir, const char *name, const char *ext) {
    int n = snprintf(out, NOTES_PATH_MAX, "%s/%s%s", dir, name, ext);
    return n > 0 && n < NOTES_PATH_MAX;
}

// `path` is `dir` or somewhere inside it (case-insensitive, like FAT).
static bool nfs_is_under(const char *path, const char *dir) {
    size_t n = strlen(dir);
    for (size_t i = 0; i < n; i++)
        if (!path[i] || nm_lower(path[i]) != nm_lower(dir[i])) return false;
    return path[n] == '\0' || path[n] == '/';
}

static bool nfs_is_root(const char *dir) { return !nm_casecmp(dir, NOTES_ROOT); }

static bool nfs_ends_with(const char *s, const char *suf) {
    size_t n = strlen(s), m = strlen(suf);
    return n > m && !nm_casecmp(s + n - m, suf);
}

// The collision check notes_unique_name() calls. `reserved` (when set) is a
// name that counts as taken even if it's free: "Archive" at the root, so a
// user's own folder can never be mistaken for the archive.
typedef struct { const char *reserved; } nfs_exists_ctx_t;

static bool nfs_exists_cb(const char *dir, const char *name, void *ctx) {
    const nfs_exists_ctx_t *c = (const nfs_exists_ctx_t *)ctx;
    if (c && c->reserved && !nm_casecmp(name, c->reserved)) return true;
    char p[NOTES_PATH_MAX];
    if (!nfs_join(p, dir, name)) return true;
    FILINFO fi;
    return f_stat(p, &fi) == FR_OK;
}

// Split a name into stem + extension for re-naming on a clash: notes keep
// ".txt", everything else (folders) has no extension.
static void nfs_split(const char *name, bool is_dir, char *stem, size_t cap, const char **ext) {
    size_t n = strlen(name);
    *ext = "";
    if (!is_dir && notes_is_txt_name(name)) { n -= 4; *ext = ".txt"; }
    if (n >= cap) n = cap - 1;
    memcpy(stem, name, n);
    stem[n] = '\0';
}

// mkdir -p for an absolute path. Existing components are fine.
static bool notes_fs_mkdirs(const char *path) {
    char p[NOTES_PATH_MAX];
    size_t n = strlen(path);
    if (n >= sizeof(p) || path[0] != '/') return false;
    memcpy(p, path, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (p[i] != '/' && p[i] != '\0') continue;
        char c = p[i];
        p[i] = '\0';
        FRESULT r = f_mkdir(p);
        if (r != FR_OK && r != FR_EXIST) return false;
        p[i] = c;
    }
    return true;
}

// FatFs's own delete_node pattern: one path buffer, extended per level.
static FRESULT nfs_delete_node(char *path, FILINFO *fi, int depth) {
    if (depth > NOTES_MAX_DEPTH) return FR_DENIED;
    DIR dj;
    FRESULT fr = f_opendir(&dj, path);
    if (fr != FR_OK) return fr;
    size_t i = strlen(path);
    path[i++] = '/';
    for (;;) {
        NOTES_FS_TICK();
        fr = f_readdir(&dj, fi);
        if (fr != FR_OK || !fi->fname[0]) break;
        size_t m = strlen(fi->fname);
        if (i + m >= NOTES_PATH_MAX) { fr = FR_INVALID_NAME; break; }
        memcpy(path + i, fi->fname, m + 1);
        fr = (fi->fattrib & AM_DIR) ? nfs_delete_node(path, fi, depth + 1) : f_unlink(path);
        if (fr != FR_OK) break;
    }
    path[--i] = '\0';
    f_closedir(&dj);
    if (fr == FR_OK) fr = f_unlink(path);
    return fr;
}

// Entries a folder holds that the picker would show (dot-files don't count).
static uint32_t nfs_visible_count(const char *dir, FILINFO *fi, bool notes_only) {
    DIR dj;
    uint32_t n = 0;
    if (f_opendir(&dj, dir) != FR_OK) return 0;
    while (f_readdir(&dj, fi) == FR_OK && fi->fname[0]) {
        NOTES_FS_TICK();
        if (fi->fname[0] == '.' || (fi->fattrib & (AM_HID | AM_SYS))) continue;
        if (notes_only && ((fi->fattrib & AM_DIR) || !notes_is_txt_name(fi->fname))) continue;
        n++;
    }
    f_closedir(&dj);
    return n;
}

// Notes and other files anywhere below `path` (a NOTES_PATH_MAX buffer,
// extended and restored in place like nfs_delete_node). Dot-names and hidden /
// system files don't count, and nor do the folders themselves.
static void nfs_count_deep(char *path, FILINFO *fi, int depth, uint32_t *notes, uint32_t *others) {
    if (depth > NOTES_MAX_DEPTH) return;
    DIR dj;
    if (f_opendir(&dj, path) != FR_OK) return;
    size_t i = strlen(path);
    path[i++] = '/';
    while (f_readdir(&dj, fi) == FR_OK && fi->fname[0]) {
        NOTES_FS_TICK();
        if (fi->fname[0] == '.' || (fi->fattrib & (AM_HID | AM_SYS))) continue;
        if (!(fi->fattrib & AM_DIR)) {
            if (notes_is_txt_name(fi->fname)) (*notes)++;
            else (*others)++;
            continue;
        }
        size_t m = strlen(fi->fname);
        if (i + m >= NOTES_PATH_MAX) continue;
        memcpy(path + i, fi->fname, m + 1);
        nfs_count_deep(path, fi, depth + 1, notes, others);
    }
    path[--i] = '\0';
    f_closedir(&dj);
}

// Notes anywhere below `path`. For the Archive's card: archived notes sit in
// mirror folders, so a top-level count would read "0 notes".
static uint32_t nfs_count_notes_deep(char *path, FILINFO *fi, int depth) {
    uint32_t notes = 0, others = 0;
    nfs_count_deep(path, fi, depth, &notes, &others);
    return notes;
}

// After something leaves the archive, remove the folders it emptied, walking
// up from `dir` to /notes/Archive itself (§2.6: Archive disappears when empty).
// A folder holding only dot-files (a Mac's .DS_Store) counts as empty.
static void nfs_prune_archive(const char *dir) {
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return;
    size_t n = strlen(dir);
    if (n < NOTES_PATH_MAX) {
        memcpy(sc->a, dir, n + 1);
        while (nfs_is_under(sc->a, NOTES_ARCHIVE)) {
            if (nfs_visible_count(sc->a, &sc->fi, false)) break;
            bool top = !nm_casecmp(sc->a, NOTES_ARCHIVE);
            if (nfs_delete_node(sc->a, &sc->fi, 0) != FR_OK || top) break;
            char *slash = strrchr(sc->a, '/');
            if (!slash) break;
            *slash = '\0';
        }
    }
    free(sc);
}

// ---------------------------------------------------------------- recovery --

// Finish or discard a save that a crash interrupted (see the header).
static void notes_fs_recover(const char *dir) {
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return;
    char *names = NULL;          // the leftovers, NUL-separated; collected first so
    size_t used = 0, cap = 0;    // the directory isn't changed under f_readdir
    DIR dj;
    if (f_opendir(&dj, dir) == FR_OK) {
        while (f_readdir(&dj, &sc->fi) == FR_OK && sc->fi.fname[0]) {
            NOTES_FS_TICK();
            const char *nm = sc->fi.fname;
            if (sc->fi.fattrib & AM_DIR) continue;
            if (!nfs_ends_with(nm, ".txt" NOTES_PART_EXT) && !nfs_ends_with(nm, ".txt" NOTES_DONE_EXT)) continue;
            size_t m = strlen(nm) + 1;
            if (used + m > cap) {
                size_t nc = cap ? cap * 2 : 256;
                while (used + m > nc) nc *= 2;
                char *p = (char *)realloc(names, nc);
                if (!p) break;
                names = p;
                cap = nc;
            }
            memcpy(names + used, nm, m);
            used += m;
        }
        f_closedir(&dj);
    }
    for (size_t o = 0; o < used; o += strlen(names + o) + 1) {
        const char *nm = names + o;
        if (!nfs_join(sc->a, dir, nm)) continue;
        if (nfs_ends_with(nm, NOTES_PART_EXT)) { f_unlink(sc->a); continue; }
        size_t fl = strlen(nm) - strlen(NOTES_DONE_EXT);           // "<final>.done" -> "<final>"
        if (fl >= sizeof(sc->stem)) continue;
        memcpy(sc->stem, nm, fl);
        sc->stem[fl] = '\0';
        if (!nfs_join(sc->b, dir, sc->stem)) continue;
        f_unlink(sc->b);                                           // the old copy, if step 3 never ran
        f_rename(sc->a, sc->b);
    }
    free(names);
    free(sc);
}

// ----------------------------------------------------------------- listing --

// List one folder for the picker (unsorted; call notes_list_sort). Notes are
// *.txt in any case; folders are directories; anything hidden, dot-named or
// a system file is skipped. At the root, "Archive" is NOTES_KIND_ARCHIVE.
// Each note's first NOTES_HEAD_BYTES give its title and @ date; a note with
// no @ line, or too big to open, is dated by its FAT creation date.
static bool notes_fs_list(const char *dir, notes_list_t *out) {
    memset(out, 0, sizeof(*out));
    notes_fs_recover(dir);
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return false;
    const bool at_root = nfs_is_root(dir);
    DIR dj;
    if (f_opendir(&dj, dir) != FR_OK) { free(sc); return false; }
    bool ok = true;
    while (ok && out->n < NOTES_MAX_ENTRIES) {
        NOTES_FS_TICK();
        if (f_readdir(&dj, &sc->fi) != FR_OK || !sc->fi.fname[0]) break;
        const char *nm = sc->fi.fname;
        if (nm[0] == '.' || (sc->fi.fattrib & (AM_HID | AM_SYS))) continue;
        uint32_t fat_key = notes_date_key(notes_date_from_fat(sc->fi.fcrdate));
        if (sc->fi.fattrib & AM_DIR) {
            uint8_t kind = (at_root && !nm_casecmp(nm, NOTES_ARCHIVE_NAME)) ? NOTES_KIND_ARCHIVE
                                                                              : NOTES_KIND_FOLDER;
            uint32_t cnt = 0;
            if (nfs_join(sc->a, dir, nm))
                cnt = (kind == NOTES_KIND_ARCHIVE) ? nfs_count_notes_deep(sc->a, &sc->fi2, 0)
                                                   : nfs_visible_count(sc->a, &sc->fi2, true);
            ok = notes_list_add(out, kind, nm, nm, strlen(nm), fat_key,
                                (uint16_t)(cnt > 0xFFFF ? 0xFFFF : cnt), 0);
            continue;
        }
        if (!notes_is_txt_name(nm)) continue;
        uint8_t flags = 0;
        uint32_t key = fat_key;
        size_t tl = 0;
        if (sc->fi.fsize > NOTES_MAX_BYTES) {
            flags |= NOTES_F_TOO_BIG;
        } else if (nfs_join(sc->a, dir, nm) && f_open(&sc->f, sc->a, FA_READ) == FR_OK) {
            UINT br = 0;
            f_read(&sc->f, sc->head, sizeof(sc->head), &br);
            f_close(&sc->f);
            notes_date_t d;
            bool has = false;
            tl = notes_head_parse(sc->head, br, sc->title, sizeof(sc->title), &d, &has);
            if (has) { key = notes_date_key(d); flags |= NOTES_F_HAS_AT; }
        }
        if (!tl) {   // empty first line (an "Untitled" note) or unreadable: show the name
            tl = strlen(nm) - 4;
            if (tl > NOTES_TITLE_SHOWN) {
                tl = NOTES_TITLE_SHOWN;
                while (tl && nm_is_cont((uint8_t)nm[tl])) tl--;
            }
            memcpy(sc->title, nm, tl);
        }
        ok = notes_list_add(out, NOTES_KIND_NOTE, nm, sc->title, tl, key, 0, flags);
    }
    f_closedir(&dj);
    free(sc);
    if (!ok) { notes_list_free(out); return false; }
    return true;
}

// ------------------------------------------------------------- read / save --

typedef enum { NOTES_READ_OK, NOTES_READ_ERR, NOTES_READ_TOO_BIG, NOTES_READ_NOMEM } notes_read_t;

// Read a whole note into a malloc'd, NUL-terminated buffer.
static notes_read_t notes_fs_read(const char *dir, const char *name, char **buf, uint32_t *len) {
    *buf = NULL;
    *len = 0;
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return NOTES_READ_NOMEM;
    notes_read_t r = NOTES_READ_ERR;
    if (nfs_join(sc->a, dir, name) && f_open(&sc->f, sc->a, FA_READ) == FR_OK) {
        FSIZE_t sz = f_size(&sc->f);
        if (sz > NOTES_MAX_BYTES) {
            r = NOTES_READ_TOO_BIG;
        } else {
            char *b = (char *)malloc((size_t)sz + 1);
            UINT br = 0;
            if (!b) r = NOTES_READ_NOMEM;
            else if (f_read(&sc->f, b, (UINT)sz, &br) == FR_OK && br == sz) {
                b[sz] = '\0';
                *buf = b;
                *len = (uint32_t)sz;
                r = NOTES_READ_OK;
            } else free(b);
        }
        f_close(&sc->f);
    }
    free(sc);
    return r;
}

// Save `doc` into `dir` under a name taken from its title (§2.3), replacing
// `old_name` (NULL for a new note). The chosen name comes back in `out_name`
// (FF_MAX_LFN + 1 bytes is always enough). See the header for the steps.
static bool notes_fs_save(const char *dir, const char *old_name, const note_doc_t *doc,
                          char *out_name, size_t cap) {
    uint32_t len = 0;
    char *buf = note_doc_serialize(doc, &len);
    if (!buf) return false;
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) { free(buf); return false; }
    char stem[NOTES_STEM_MAX + 2];
    notes_sanitize_stem(doc->ln[0].s, doc->ln[0].len, stem);
    bool ok = notes_unique_name(dir, stem, ".txt", old_name, nfs_exists_cb, NULL, out_name, cap) &&
              nfs_join_ext(sc->a, dir, out_name, NOTES_PART_EXT) &&
              nfs_join_ext(sc->b, dir, out_name, NOTES_DONE_EXT) &&
              nfs_join(sc->c, dir, out_name);
    if (ok) {
        f_unlink(sc->a);
        f_unlink(sc->b);
        UINT bw = 0;
        ok = f_open(&sc->f, sc->a, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK;
        if (ok) {
            ok = f_write(&sc->f, buf, len, &bw) == FR_OK && bw == len;
            ok = (f_close(&sc->f) == FR_OK) && ok;
            if (!ok) f_unlink(sc->a);
        }
    }
    ok = ok && f_rename(sc->a, sc->b) == FR_OK;
    if (ok && old_name) {
        char *old = sc->stem;   // reuse: the old file's full path
        if (nfs_join(old, dir, old_name)) {
            FRESULT r = f_unlink(old);
            ok = (r == FR_OK || r == FR_NO_FILE);
        }
    }
    ok = ok && f_rename(sc->b, sc->c) == FR_OK;
    free(sc);
    free(buf);
    return ok;
}

// ----------------------------------------------------------------- folders --

// New folder `raw` (as typed) inside `dir`. Final name in `out`.
static bool notes_fs_mkdir(const char *dir, const char *raw, size_t raw_len, char *out, size_t cap) {
    char stem[NOTES_STEM_MAX + 2];
    notes_sanitize_stem(raw, raw_len, stem);
    nfs_exists_ctx_t c = { nfs_is_root(dir) ? NOTES_ARCHIVE_NAME : NULL };
    char p[NOTES_PATH_MAX];
    return notes_unique_name(dir, stem, "", NULL, nfs_exists_cb, &c, out, cap) &&
           nfs_join(p, dir, out) && f_mkdir(p) == FR_OK;
}

// Rename folder `name` in `dir` to `raw` (as typed). The root's Archive can't be
// renamed (it would stop being the archive).
static bool notes_fs_rename_folder(const char *dir, const char *name, const char *raw, size_t raw_len,
                                   char *out, size_t cap) {
    if (nfs_is_root(dir) && !nm_casecmp(name, NOTES_ARCHIVE_NAME)) return false;
    char stem[NOTES_STEM_MAX + 2];
    notes_sanitize_stem(raw, raw_len, stem);
    nfs_exists_ctx_t c = { nfs_is_root(dir) ? NOTES_ARCHIVE_NAME : NULL };
    if (!notes_unique_name(dir, stem, "", name, nfs_exists_cb, &c, out, cap)) return false;
    if (!strcmp(out, name)) return true;
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return false;
    bool ok = nfs_join(sc->a, dir, name) && nfs_join(sc->b, dir, out) && f_rename(sc->a, sc->b) == FR_OK;
    free(sc);
    return ok;
}

// Delete a note, or a folder with everything in it (the UI confirms first).
static bool notes_fs_delete(const char *dir, const char *name) {
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return false;
    bool ok = nfs_join(sc->a, dir, name) && f_stat(sc->a, &sc->fi) == FR_OK;
    if (ok) ok = ((sc->fi.fattrib & AM_DIR) ? nfs_delete_node(sc->a, &sc->fi, 0) : f_unlink(sc->a)) == FR_OK;
    free(sc);
    if (ok && nfs_is_under(dir, NOTES_ARCHIVE)) nfs_prune_archive(dir);
    return ok;
}

// "Move to Folder": `name` from `from_dir` into `to_dir`, renamed "(2)" on a
// clash. A folder can't move into itself or below itself.
static bool notes_fs_move(const char *from_dir, const char *name, const char *to_dir, char *out, size_t cap) {
    if (!nm_casecmp(from_dir, to_dir)) {
        int n = snprintf(out, cap, "%s", name);
        return n > 0 && (size_t)n < cap;
    }
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return false;
    bool ok = nfs_join(sc->a, from_dir, name) && f_stat(sc->a, &sc->fi) == FR_OK;
    bool is_dir = ok && (sc->fi.fattrib & AM_DIR);
    if (ok && is_dir && nfs_is_under(to_dir, sc->a)) ok = false;
    if (ok && is_dir && nfs_is_root(from_dir) && !nm_casecmp(name, NOTES_ARCHIVE_NAME)) ok = false;
    if (ok) {
        const char *ext;
        nfs_split(name, is_dir, sc->stem, sizeof(sc->stem), &ext);
        nfs_exists_ctx_t c = { (is_dir && nfs_is_root(to_dir)) ? NOTES_ARCHIVE_NAME : NULL };
        ok = notes_unique_name(to_dir, sc->stem, ext, NULL, nfs_exists_cb, &c, out, cap) &&
             nfs_join(sc->b, to_dir, out) && f_rename(sc->a, sc->b) == FR_OK;
    }
    free(sc);
    if (ok && nfs_is_under(from_dir, NOTES_ARCHIVE)) nfs_prune_archive(from_dir);
    return ok;
}

// ----------------------------------------------------------------- archive --

// Move `name` from `from_dir` into `to_dir`, MERGING into a folder of the same
// name that's already there (child by child), so the archive keeps mirroring
// the real folders: archive a note from Life, then archive Life itself, and
// both land in Archive/Life. A clash between two notes renames with "(2)".
static bool nfs_merge_into(const char *from_dir, const char *name, const char *to_dir, int depth) {
    if (depth > NOTES_MAX_DEPTH) return false;
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return false;
    bool ok = nfs_join(sc->a, from_dir, name) && nfs_join(sc->b, to_dir, name) &&
              f_stat(sc->a, &sc->fi) == FR_OK;
    bool is_dir = ok && (sc->fi.fattrib & AM_DIR);
    if (ok && is_dir && f_stat(sc->b, &sc->fi2) == FR_OK && (sc->fi2.fattrib & AM_DIR)) {
        // The folder is already there: move the children in, then drop the
        // emptied source. Names are copied out first -- the recursion reuses
        // its own scratch, and the source changes as children leave it.
        char *names = NULL;
        size_t used = 0, cap = 0;
        DIR dj;
        const bool opened = f_opendir(&dj, sc->a) == FR_OK;
        ok = opened;
        while (ok && f_readdir(&dj, &sc->fi) == FR_OK && sc->fi.fname[0]) {
            NOTES_FS_TICK();
            size_t m = strlen(sc->fi.fname) + 1;
            if (used + m > cap) {
                size_t nc = cap ? cap * 2 : 512;
                while (used + m > nc) nc *= 2;
                char *p = (char *)realloc(names, nc);
                if (!p) { ok = false; break; }
                names = p;
                cap = nc;
            }
            memcpy(names + used, sc->fi.fname, m);
            used += m;
        }
        if (opened) f_closedir(&dj);
        for (size_t o = 0; ok && o < used; o += strlen(names + o) + 1)
            ok = nfs_merge_into(sc->a, names + o, sc->b, depth + 1);
        free(names);
        if (ok) ok = f_unlink(sc->a) == FR_OK;
    } else if (ok) {
        const char *ext;
        nfs_split(name, is_dir, sc->stem, sizeof(sc->stem), &ext);
        ok = notes_unique_name(to_dir, sc->stem, ext, NULL, nfs_exists_cb, NULL, sc->name,
                               sizeof(sc->name)) &&
             nfs_join(sc->b, to_dir, sc->name) && f_rename(sc->a, sc->b) == FR_OK;
    }
    free(sc);
    return ok;
}

// Archive (§2.6): /notes/<path>/<name> -> /notes/Archive/<path>/<name>.
static bool notes_fs_archive(const char *dir, const char *name) {
    if (!nfs_is_under(dir, NOTES_ROOT) || nfs_is_under(dir, NOTES_ARCHIVE)) return false;
    if (nfs_is_root(dir) && !nm_casecmp(name, NOTES_ARCHIVE_NAME)) return false;
    char to[NOTES_PATH_MAX];
    int n = snprintf(to, sizeof(to), "%s%s", NOTES_ARCHIVE, dir + strlen(NOTES_ROOT));
    return n > 0 && n < (int)sizeof(to) && notes_fs_mkdirs(to) && nfs_merge_into(dir, name, to, 0);
}

// Unarchive: back to the folder it came from, recreated if it was deleted,
// then the archive folders it emptied are removed.
static bool notes_fs_unarchive(const char *dir, const char *name) {
    if (!nfs_is_under(dir, NOTES_ARCHIVE)) return false;
    char to[NOTES_PATH_MAX];
    int n = snprintf(to, sizeof(to), "%s%s", NOTES_ROOT, dir + strlen(NOTES_ARCHIVE));
    bool ok = n > 0 && n < (int)sizeof(to) && notes_fs_mkdirs(to) && nfs_merge_into(dir, name, to, 0);
    if (ok) nfs_prune_archive(dir);
    return ok;
}

// --------------------------------------------------------------- item menu --
// The helpers behind the picker's and the editor's Select menus (§6).

// What deleting folder `name` in `dir` takes with it: the notes anywhere below
// it, and the other files (a computer may have put pictures there). The
// second Delete question names them, because delete removes everything below
// -- a card's "4 notes" only counts the notes directly inside.
static bool notes_fs_count_contents(const char *dir, const char *name, uint32_t *notes, uint32_t *others) {
    *notes = *others = 0;
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return false;
    bool ok = nfs_join(sc->a, dir, name);
    if (ok) nfs_count_deep(sc->a, &sc->fi, 0, notes, others);
    free(sc);
    return ok;
}

// Tree order for the Move list: case-insensitive, with '/' sorting before every
// other character, so a folder is followed by its own subfolders ("Life",
// "Life/Recipes") before its next sibling ("Life (2)").
static const char *s_nfs_tree_pool;

static int nfs_tree_cmp(const void *pa, const void *pb) {
    const char *a = s_nfs_tree_pool + ((const notes_entry_t *)pa)->name;
    const char *b = s_nfs_tree_pool + ((const notes_entry_t *)pb)->name;
    for (;; a++, b++) {
        int ca = (*a == '/') ? 1 : (unsigned char)nm_lower(*a);
        int cb = (*b == '/') ? 1 : (unsigned char)nm_lower(*b);
        if (ca != cb || !ca) return ca - cb;
    }
}

// Every folder below `path` that can take the item (see notes_fs_move_targets);
// `path` is a NOTES_PATH_MAX buffer, extended and restored in place.
static void nfs_collect_dirs(char *path, FILINFO *fi, int depth, const char *from_dir, const char *moving,
                             notes_list_t *out, bool *ok) {
    if (depth > NOTES_MAX_DEPTH) return;
    DIR dj;
    if (f_opendir(&dj, path) != FR_OK) return;
    const bool at_root = nfs_is_root(path);
    size_t i = strlen(path);
    path[i++] = '/';
    while (*ok && out->n < NOTES_MAX_ENTRIES && f_readdir(&dj, fi) == FR_OK && fi->fname[0]) {
        NOTES_FS_TICK();
        if (!(fi->fattrib & AM_DIR) || fi->fname[0] == '.' || (fi->fattrib & (AM_HID | AM_SYS))) continue;
        if (at_root && !nm_casecmp(fi->fname, NOTES_ARCHIVE_NAME)) continue;   // it has its own action
        size_t m = strlen(fi->fname);
        if (i + m >= NOTES_PATH_MAX) continue;
        memcpy(path + i, fi->fname, m + 1);
        if (moving && nfs_is_under(path, moving)) continue;                     // not into itself
        if (nm_casecmp(path, from_dir)) {                                       // where it is already
            const char *label = path + strlen(NOTES_ROOT) + 1;
            *ok = notes_list_add(out, NOTES_KIND_FOLDER, path, label, strlen(label), 0, 0, 0);
        }
        nfs_collect_dirs(path, fi, depth + 1, from_dir, moving, out, ok);
    }
    path[--i] = '\0';
    f_closedir(&dj);
}

// "Move to Folder ->" (§6): the folders an item in `from_dir` can move to, in
// tree order -- /notes itself first, then every folder, each followed by its
// subfolders. Left out: the Archive and everything in it (Archive has its own
// action), `from_dir` (it's there already), and when a FOLDER is moving
// (`moving` = its full path, else NULL) that folder and everything below it.
// Entry name = the full path; title = the row's text: "/notes", or the path
// below /notes ("Life/Recipes").
static bool notes_fs_move_targets(const char *from_dir, const char *moving, notes_list_t *out) {
    memset(out, 0, sizeof(*out));
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return false;
    bool ok = true;
    if (!nfs_is_root(from_dir))
        ok = notes_list_add(out, NOTES_KIND_FOLDER, NOTES_ROOT, NOTES_ROOT, strlen(NOTES_ROOT), 0, 0, 0);
    if (ok) {
        memcpy(sc->a, NOTES_ROOT, sizeof(NOTES_ROOT));
        nfs_collect_dirs(sc->a, &sc->fi, 0, from_dir, moving, out, &ok);
    }
    free(sc);
    if (!ok) { notes_list_free(out); return false; }
    if (out->n > 1) {
        s_nfs_tree_pool = out->pool;
        qsort(out->e, out->n, sizeof(notes_entry_t), nfs_tree_cmp);
        s_nfs_tree_pool = NULL;
    }
    return true;
}

// The folder on screen can disappear: a delete, move or unarchive inside the
// Archive prunes the folders it empties (nfs_prune_archive), possibly the one
// being shown. Cut `dir` back to the nearest folder that still exists, never
// above /notes. True if it had to; `child` then holds the name of the vanished
// folder directly under the one kept.
static bool notes_fs_existing_dir(char *dir, char *child, size_t cap) {
    bool moved = false;
    FILINFO fi;
    while (!nfs_is_root(dir)) {
        if (f_stat(dir, &fi) == FR_OK && (fi.fattrib & AM_DIR)) break;
        char *slash = strrchr(dir, '/');
        if (!slash || slash == dir) break;
        snprintf(child, cap, "%s", slash + 1);
        *slash = '\0';
        moved = true;
    }
    return moved;
}

// ------------------------------------------------------------------- prefs --

static bool notes_fs_load_sort_by_name(void) {
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return false;
    uint8_t b = 0;
    UINT br = 0;
    if (f_open(&sc->f, NOTES_PREFS_PATH, FA_READ) == FR_OK) {
        f_read(&sc->f, &b, 1, &br);
        f_close(&sc->f);
    }
    free(sc);
    return br == 1 && b == 1;
}

static bool notes_fs_save_sort_by_name(bool by_name) {
    nfs_scratch_t *sc = (nfs_scratch_t *)malloc(sizeof(nfs_scratch_t));
    if (!sc) return false;
    uint8_t b = by_name ? 1 : 0;
    UINT bw = 0;
    bool ok = f_open(&sc->f, NOTES_PREFS_PATH, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK;
    if (ok) {
        ok = f_write(&sc->f, &b, 1, &bw) == FR_OK && bw == 1;
        ok = (f_close(&sc->f) == FR_OK) && ok;
    }
    free(sc);
    return ok;
}

#endif /* NOTES_FS_H */
