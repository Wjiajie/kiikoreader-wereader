// A marker becomes visible only after all four streams have reached durable chapter boundaries.
#include "weread_checkpoint.h"
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "zlib.h"
#include "zip_reader.h"
#ifndef WR_DIR
#define WR_DIR "/sdcard/.weread"
#endif

#define DOWNLOADS WR_DIR "/downloads"
#define CHECKPOINT_VERSION 0x57520101u
enum { SLOT_A = WR_CHAPTER + 1, SLOT_B, FILE_COUNT };
static const char *const names[] = {
    "book.epub.part", "central.part", "opf.part", "nav.part", "chapter.part", "state.bin", "state.alt"
};

static bool make_dir(const char *dir) {
    return mkdir(dir, 0775) == 0 || errno == EEXIST;
}

static bool location(wr_download_t *t, uint32_t library, const char *id, bool create) {
    memset(t, 0, sizeof(*t));
    if (!id || !*id || strlen(id) >= WR_ID ||
        strspn(id, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-.~") != strlen(id))
        return false;
    char parent[WR_PATH];
    snprintf(parent, sizeof(parent), DOWNLOADS "/%08lx", (unsigned long)library);
    // Encode IDs because FAT filenames are case-insensitive and trim trailing dots.
    static const char hex[] = "0123456789abcdef";
    char key[WR_ID * 2];
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)id; *p; ++p) {
        key[n++] = hex[*p >> 4];
        key[n++] = hex[*p & 15];
    }
    key[n] = 0;
    int len = snprintf(t->dir, sizeof(t->dir), "%s/%s", parent, key);
    if (len <= 0 || len >= WR_PATH - 20) return false;
    return !create || (make_dir(DOWNLOADS) && make_dir(parent) && make_dir(t->dir));
}

bool wr_download_path(const wr_download_t *t, unsigned file, char path[WR_PATH]) {
    if (file >= FILE_COUNT || !t->dir[0]) return false;
    int n = snprintf(path, WR_PATH, "%s/%s", t->dir, names[file]);
    return n > 0 && n < WR_PATH;
}

static uint32_t checksum(const wr_checkpoint_t *s) {
    return crc32(0, (const unsigned char *)s, offsetof(wr_checkpoint_t, checksum));
}

static bool load(wr_download_t *t, uint32_t library, const char *id) {
    char path[WR_PATH];
    for (unsigned slot = SLOT_A; slot <= SLOT_B; ++slot) {
        if (!wr_download_path(t, slot, path)) return false;
        FILE *f = fopen(path, "rb");
        if (!f) {
            if (errno != ENOENT) return false;
            continue;
        }
        wr_checkpoint_t s;
        bool full = fread(&s, sizeof(s), 1, f) == 1;
        bool io = ferror(f);
        if (fclose(f) || io) return false;
        if (!full || s.version != CHECKPOINT_VERSION || s.checksum != checksum(&s) ||
            s.library != library || strncmp(s.id, id, sizeof(s.id)) ||
            !s.total || s.total > ZIP_ENTRY_MAX - 4 || !s.done || s.done > s.total ||
            s.entries < s.done + 2 || s.entries > ZIP_ENTRY_MAX - 2 || !s.next_image ||
            s.done <= t->state.done) continue;
        bool valid = true;
        for (unsigned j = 0; j < WR_STREAMS; ++j) {
            struct stat st;
            if (!wr_download_path(t, j, path)) return false;
            if (stat(path, &st)) {
                if (errno != ENOENT) return false;
                valid = false;
                break;
            }
            if (!s.length[j] || s.length[j] > LONG_MAX || st.st_size < (long)s.length[j]) valid = false;
        }
        if (valid) t->state = s;
    }
    return true;
}

bool wr_checkpoint_find(wr_download_t *t, uint32_t library, const char *id) {
    return location(t, library, id, false) && load(t, library, id) && t->state.done;
}

bool wr_checkpoint_remove(uint32_t library, const char *id) {
    wr_download_t t;
    if (!location(&t, library, id, false)) return false;
    char path[WR_PATH];
    for (unsigned j = FILE_COUNT; j > 0; --j) {
        if (!wr_download_path(&t, j - 1, path) || (unlink(path) && errno != ENOENT)) return false;
    }
    return rmdir(t.dir) == 0 || errno == ENOENT;
}

bool wr_checkpoint_close(wr_download_t *t) {
    bool ok = true;
    for (unsigned j = 0; j < WR_STREAMS; ++j) {
        if (t->stream[j] && fclose(t->stream[j])) ok = false;
        t->stream[j] = NULL;
    }
    return ok;
}

bool wr_checkpoint_open(wr_download_t *t, uint32_t library, const char *id,
                        uint32_t toc, unsigned total, bool *changed) {
    *changed = false;
    if (!location(t, library, id, true) || !load(t, library, id)) return false;
    if (t->state.done && (t->state.toc != toc || t->state.total != total)) {
        *changed = true;
        return false;
    }
    char path[WR_PATH];
    // A short stream might grow past an invalid newer marker during this attempt.
    // Retire the alternate before appending so a second reset cannot resurrect it.
    for (unsigned slot = SLOT_A; slot <= SLOT_B; ++slot) {
        if (t->state.done && slot == (t->state.done % 2 ? SLOT_A : SLOT_B)) continue;
        if (!wr_download_path(t, slot, path) || (unlink(path) && errno != ENOENT)) return false;
    }
    if (!t->state.done) {
        t->state = (wr_checkpoint_t){.version=CHECKPOINT_VERSION, .library=library,
                                     .toc=toc, .total=total, .next_image=1};
        strcpy(t->state.id, id);
    }
    for (unsigned j = 0; j < WR_STREAMS; ++j) {
        if (!wr_download_path(t, j, path)) goto fail;
        FILE *f = t->stream[j] = fopen(path, t->state.done ? "r+b" : "w+b");
        if (!f) goto fail;
        (void)setvbuf(f, NULL, _IOFBF, j == WR_BOOK_FILE ? 8192 : 2048);
        if (t->state.done && (ftruncate(fileno(f), t->state.length[j]) ||
            fseek(f, (long)t->state.length[j], SEEK_SET))) goto fail;
    }
    return true;
fail:
    wr_checkpoint_close(t);
    return false;
}

bool wr_checkpoint_save(wr_download_t *t, unsigned done, unsigned entries, unsigned next_image) {
    if (done != t->state.done + 1 || done > t->state.total || entries > ZIP_ENTRY_MAX - 2) return false;
    wr_checkpoint_t next = t->state;
    next.done = done;
    next.entries = entries;
    next.next_image = next_image;
    for (unsigned j = 0; j < WR_STREAMS; ++j) {
        FILE *f = t->stream[j];
        if (!f || ferror(f) || fflush(f) || fsync(fileno(f))) return false;
        long n = ftell(f);
        if (n <= 0 || (unsigned long)n > UINT32_MAX) return false;
        next.length[j] = (uint32_t)n;
    }
    next.checksum = checksum(&next);
    char path[WR_PATH];
    if (!wr_download_path(t, done % 2 ? SLOT_A : SLOT_B, path)) return false;
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(&next, sizeof(next), 1, f) == 1 && !fflush(f) && !fsync(fileno(f));
    if (fclose(f)) ok = false;
    if (ok) t->state = next;
    return ok;
}
