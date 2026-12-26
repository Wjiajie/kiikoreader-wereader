/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：阅读器正文划线本地持久化（JSONL），缓存置于 PSRAM。
 * English: Local JSONL persistence for reader body highlights, cached in PSRAM.
 */
#include "book_highlights.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs.h"
#include "read_pico_sd.h"
#include "read_pico_sd_access.h"

#define HL_TAG "highlights"
#define HL_SD_DIR "/sdcard/.readpico"
#define HL_SD_PATH HL_SD_DIR "/highlights.jsonl"
#define HL_FLASH_PATH "/flash/books/.highlights.jsonl"
#define HL_LINE_CAP 2048u
#define HL_NVS_NS "highlights"
#define HL_NVS_KEY_RAND "rand"
#define HL_PSRAM_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

static book_highlight_t *s_items;
static size_t s_count;
static uint32_t s_next_id = 1;
static uint32_t s_revision;
static bool s_loaded;
static char s_loaded_path[64];

static bool ensure_buf(void) {
    if (s_items) return true;
    s_items = heap_caps_calloc(BOOK_HIGHLIGHT_MAX, sizeof(*s_items), HL_PSRAM_CAPS);
    if (!s_items) s_items = calloc(BOOK_HIGHLIGHT_MAX, sizeof(*s_items));
    return s_items != NULL;
}

static bool active_path(char out[64], bool *is_sd) {
    read_pico_sd_info_t sd = {0};
    read_pico_sd_get_info(&sd);
    if (sd.mounted) {
        snprintf(out, 64, "%s", HL_SD_PATH);
        if (is_sd) *is_sd = true;
        return true;
    }
    if (book_store_flash_ready()) {
        snprintf(out, 64, "%s", HL_FLASH_PATH);
        if (is_sd) *is_sd = false;
        return true;
    }
    out[0] = 0;
    if (is_sd) *is_sd = false;
    return false;
}

static void copy_utf8(char *dst, size_t cap, const char *src) {
    if (!dst || !cap) return;
    if (!src) { dst[0] = 0; return; }
    size_t len = strnlen(src, cap);
    if (len >= cap) {
        len = cap - 1;
        while (len && ((unsigned char)src[len] & 0xc0) == 0x80) --len;
    }
    memcpy(dst, src, len);
    dst[len] = 0;
}

static void clean_text(char *dst, size_t cap, const char *src) {
    if (!dst || !cap) return;
    dst[0] = 0;
    if (!src) return;
    size_t out = 0;
    bool need_space = false;
    bool truncated = false;
    const unsigned char *p = (const unsigned char *)src;
    while (*p) {
        if (*p == '\r' || *p == '\n' || *p == '\t' || *p == ' ') {
            if (out > 0) need_space = true;
            ++p;
            continue;
        }
        size_t n = *p < 0x80 ? 1 : *p < 0xe0 ? 2 : *p < 0xf0 ? 3 : 4;
        if (strnlen((const char *)p, n) < n) break;
        size_t extra = need_space ? 1 : 0;
        if (out + extra + n + 4 >= cap) {
            truncated = true;
            break;
        }
        if (need_space) {
            dst[out++] = ' ';
            need_space = false;
        }
        memcpy(dst + out, p, n);
        out += n;
        p += n;
    }
    while (out > 0 && dst[out - 1] == ' ') --out;
    if (truncated && out + 4 < cap) {
        memcpy(dst + out, "…", 3);
        out += 3;
    }
    dst[out] = 0;
}

static int compare_newest_first(const void *a, const void *b) {
    const book_highlight_t *ha = (const book_highlight_t *)a;
    const book_highlight_t *hb = (const book_highlight_t *)b;
    if (ha->id < hb->id) return 1;
    if (ha->id > hb->id) return -1;
    return 0;
}

static bool ensure_dir(const char *path) {
    struct stat st;
    if (!stat(path, &st)) return S_ISDIR(st.st_mode);
    return mkdir(path, 0755) == 0 || errno == EEXIST;
}

static bool save_locked_path(const char *path, bool is_sd) {
    if (!ensure_buf()) return false;
    if (is_sd && !ensure_dir(HL_SD_DIR)) {
        ESP_LOGW(HL_TAG, "mkdir failed: %s errno=%d", HL_SD_DIR, errno);
        return false;
    }
    char temp[80];
    if (snprintf(temp, sizeof(temp), "%s.tmp", path) >= (int)sizeof(temp)) return false;
    FILE *file = fopen(temp, "wb");
    if (!file) {
        ESP_LOGW(HL_TAG, "open write failed: %s errno=%d", temp, errno);
        return false;
    }
    bool ok = true;
    for (size_t i = 0; i < s_count && ok; ++i) {
        const book_highlight_t *h = &s_items[i];
        cJSON *obj = cJSON_CreateObject();
        if (!obj) { ok = false; break; }
        cJSON_AddNumberToObject(obj, "id", (double)h->id);
        cJSON_AddNumberToObject(obj, "ts", (double)h->created_s);
        cJSON_AddStringToObject(obj, "path", h->path);
        cJSON_AddStringToObject(obj, "title", h->title);
        cJSON_AddStringToObject(obj, "author", h->author);
        cJSON_AddNumberToObject(obj, "ch", (double)h->chapter);
        cJSON_AddNumberToObject(obj, "s", (double)h->byte_start);
        cJSON_AddNumberToObject(obj, "e", (double)h->byte_end);
        cJSON_AddStringToObject(obj, "t", h->text);
        char *line = cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
        if (!line) { ok = false; break; }
        size_t len = strlen(line);
        ok = fwrite(line, 1, len, file) == len && fputc('\n', file) == '\n';
        cJSON_free(line);
    }
    if (ok && fflush(file) != 0) ok = false;
    if (fclose(file) != 0) ok = false;
    if (!ok) {
        unlink(temp);
        return false;
    }
    (void)unlink(path);
    if (rename(temp, path) != 0) {
        ESP_LOGW(HL_TAG, "rename failed: %s -> %s errno=%d", temp, path, errno);
        unlink(temp);
        return false;
    }
    return true;
}

static bool save_all(void) {
    char path[64];
    bool is_sd = false;
    if (!active_path(path, &is_sd)) return false;
    if (is_sd) {
        read_pico_sd_access_scope_t scope = read_pico_sd_access_scope(path);
        if (!scope.allowed) {
            read_pico_sd_access_scope_end(&scope);
            return false;
        }
        bool ok = save_locked_path(path, true);
        read_pico_sd_access_scope_end(&scope);
        if (ok) {
            snprintf(s_loaded_path, sizeof(s_loaded_path), "%s", path);
            s_loaded = true;
            ++s_revision;
        }
        return ok;
    }
    bool ok = save_locked_path(path, false);
    if (ok) {
        snprintf(s_loaded_path, sizeof(s_loaded_path), "%s", path);
        s_loaded = true;
        ++s_revision;
    }
    return ok;
}

void book_highlights_reload(void) {
    if (!ensure_buf()) return;
    char path[64];
    bool is_sd = false;
    if (!active_path(path, &is_sd)) {
        if (s_count || s_loaded) {
            s_count = 0;
            s_loaded = false;
            s_loaded_path[0] = 0;
            ++s_revision;
        }
        return;
    }
    FILE *file = NULL;
    read_pico_sd_access_scope_t scope = {0};
    if (is_sd) {
        scope = read_pico_sd_access_scope(path);
        if (!scope.allowed) {
            read_pico_sd_access_scope_end(&scope);
            return;
        }
    }
    file = fopen(path, "rb");
    s_count = 0;
    s_next_id = 1;
    if (!file) {
        if (is_sd) read_pico_sd_access_scope_end(&scope);
        snprintf(s_loaded_path, sizeof(s_loaded_path), "%s", path);
        s_loaded = true;
        ++s_revision;
        return;
    }
    char *line = heap_caps_malloc(HL_LINE_CAP, HL_PSRAM_CAPS);
    if (!line) line = malloc(HL_LINE_CAP);
    if (line) {
        while (s_count < BOOK_HIGHLIGHT_MAX && fgets(line, (int)HL_LINE_CAP, file)) {
            cJSON *obj = cJSON_Parse(line);
            if (!cJSON_IsObject(obj)) {
                cJSON_Delete(obj);
                continue;
            }
            const cJSON *j_path = cJSON_GetObjectItemCaseSensitive(obj, "path");
            const cJSON *j_text = cJSON_GetObjectItemCaseSensitive(obj, "t");
            const cJSON *j_ch = cJSON_GetObjectItemCaseSensitive(obj, "ch");
            const cJSON *j_s = cJSON_GetObjectItemCaseSensitive(obj, "s");
            const cJSON *j_e = cJSON_GetObjectItemCaseSensitive(obj, "e");
            if (!cJSON_IsString(j_path) || !j_path->valuestring[0] ||
                !cJSON_IsString(j_text) || !j_text->valuestring[0] ||
                !cJSON_IsNumber(j_ch) || !cJSON_IsNumber(j_s) || !cJSON_IsNumber(j_e)) {
                cJSON_Delete(obj);
                continue;
            }
            uint32_t start = (uint32_t)j_s->valuedouble;
            uint32_t end = (uint32_t)j_e->valuedouble;
            if (end <= start) {
                cJSON_Delete(obj);
                continue;
            }
            book_highlight_t *h = &s_items[s_count];
            memset(h, 0, sizeof(*h));
            const cJSON *j_id = cJSON_GetObjectItemCaseSensitive(obj, "id");
            const cJSON *j_ts = cJSON_GetObjectItemCaseSensitive(obj, "ts");
            const cJSON *j_title = cJSON_GetObjectItemCaseSensitive(obj, "title");
            const cJSON *j_author = cJSON_GetObjectItemCaseSensitive(obj, "author");
            h->id = cJSON_IsNumber(j_id) && j_id->valuedouble >= 1 ? (uint32_t)j_id->valuedouble : s_next_id;
            if (h->id >= s_next_id) s_next_id = h->id + 1;
            h->created_s = cJSON_IsNumber(j_ts) && j_ts->valuedouble > 0 ? (uint32_t)j_ts->valuedouble : 0;
            h->chapter = (uint16_t)j_ch->valuedouble;
            h->byte_start = start;
            h->byte_end = end;
            copy_utf8(h->path, sizeof(h->path), j_path->valuestring);
            copy_utf8(h->title, sizeof(h->title), cJSON_IsString(j_title) ? j_title->valuestring : "");
            copy_utf8(h->author, sizeof(h->author), cJSON_IsString(j_author) ? j_author->valuestring : "");
            clean_text(h->text, sizeof(h->text), j_text->valuestring);
            cJSON_Delete(obj);
            if (h->text[0]) ++s_count;
        }
        free(line);
    }
    fclose(file);
    if (is_sd) read_pico_sd_access_scope_end(&scope);
    if (s_count > 1) qsort(s_items, s_count, sizeof(*s_items), compare_newest_first);
    snprintf(s_loaded_path, sizeof(s_loaded_path), "%s", path);
    s_loaded = true;
    ++s_revision;
    ESP_LOGI(HL_TAG, "loaded %u highlights from %s", (unsigned)s_count, path);
}

static void ensure_loaded(void) {
    char path[64];
    bool is_sd = false;
    if (!active_path(path, &is_sd)) return;
    if (!s_loaded || strcmp(path, s_loaded_path)) book_highlights_reload();
}

uint32_t book_highlights_revision(void) { return s_revision; }

size_t book_highlights_count(void) {
    return s_items ? s_count : 0;
}

bool book_highlights_get(size_t index, book_highlight_t *out) {
    if (!s_items || !out || index >= s_count) return false;
    *out = s_items[index];
    return true;
}

size_t book_highlights_for_chapter(const char *path, uint16_t chapter,
                                   book_layout_span_t *out, size_t cap) {
    if (!s_items || !path || !path[0] || !out || !cap) return 0;
    size_t n = 0;
    for (size_t i = 0; i < s_count && n < cap; ++i) {
        if (s_items[i].chapter == chapter && !strcmp(s_items[i].path, path)) {
            out[n].start = s_items[i].byte_start;
            out[n].end = s_items[i].byte_end;
            ++n;
        }
    }
    return n;
}

size_t book_highlights_for_book(const char *path, size_t *indices, size_t cap) {
    if (!s_items || !path || !path[0] || !indices || !cap) return 0;
    size_t n = 0;
    for (size_t i = 0; i < s_count && n < cap; ++i) {
        if (!strcmp(s_items[i].path, path)) indices[n++] = i;
    }
    return n;
}

uint32_t book_highlights_find_overlapping(const char *path, uint16_t chapter,
                                          uint32_t start, uint32_t end,
                                          book_highlight_t *out) {
    if (!s_items || !path || !path[0] || end <= start) return 0;
    for (size_t i = 0; i < s_count; ++i) {
        if (s_items[i].chapter != chapter || strcmp(s_items[i].path, path)) continue;
        if (s_items[i].byte_start < end && start < s_items[i].byte_end) {
            if (out) *out = s_items[i];
            return s_items[i].id;
        }
    }
    return 0;
}

bool book_highlights_add(const char *path, const char *title, const char *author,
                         uint16_t chapter, uint32_t byte_start, uint32_t byte_end,
                         const char *text) {
    if (!path || !path[0] || !text || !text[0] || byte_end <= byte_start) return false;
    ensure_loaded();
    if (!ensure_buf()) return false;
    book_highlight_t entry = {0};
    clean_text(entry.text, sizeof(entry.text), text);
    if (!entry.text[0]) return false;
    entry.id = s_next_id++;
    time_t now = time(NULL);
    entry.created_s = now >= 1704067200 ? (uint32_t)now : 0;
    entry.chapter = chapter;
    entry.byte_start = byte_start;
    entry.byte_end = byte_end;
    copy_utf8(entry.path, sizeof(entry.path), path);
    copy_utf8(entry.title, sizeof(entry.title), title ? title : "");
    copy_utf8(entry.author, sizeof(entry.author), author ? author : "");

    // 先剔除同书同章重叠旧记录，避免扩选或重复长按产生冗余条目。
    size_t keep = 0;
    for (size_t i = 0; i < s_count; ++i) {
        if (s_items[i].chapter == chapter && !strcmp(s_items[i].path, path) &&
            s_items[i].byte_start < byte_end && byte_start < s_items[i].byte_end) {
            continue;
        }
        if (keep != i) s_items[keep] = s_items[i];
        ++keep;
    }
    if (keep >= BOOK_HIGHLIGHT_MAX) keep = BOOK_HIGHLIGHT_MAX - 1;
    if (keep > 0) memmove(&s_items[1], &s_items[0], keep * sizeof(*s_items));
    s_items[0] = entry;
    s_count = keep + 1;
    if (!save_all()) {
        book_highlights_reload();
        return false;
    }
    return true;
}

bool book_highlights_remove(uint32_t id) {
    if (!id) return false;
    ensure_loaded();
    if (!s_items) return false;
    size_t pos = s_count;
    for (size_t i = 0; i < s_count; ++i) {
        if (s_items[i].id == id) { pos = i; break; }
    }
    if (pos == s_count) return false;
    if (pos + 1 < s_count)
        memmove(&s_items[pos], &s_items[pos + 1], (s_count - pos - 1) * sizeof(*s_items));
    --s_count;
    if (!save_all()) {
        book_highlights_reload();
        return false;
    }
    return true;
}

bool book_highlights_home_random(void) {
    nvs_handle_t h;
    if (nvs_open(HL_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t value = 0;
    esp_err_t err = nvs_get_u8(h, HL_NVS_KEY_RAND, &value);
    nvs_close(h);
    return err == ESP_OK && value != 0;
}

bool book_highlights_set_home_random(bool random) {
    nvs_handle_t h;
    if (nvs_open(HL_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_u8(h, HL_NVS_KEY_RAND, random ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}
