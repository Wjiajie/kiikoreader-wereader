// Stream the large books array. Only one entry and the surrounding response are parsed at once.
#include "weread_internal.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"

typedef struct { char *s; size_t len, cap; } buffer_t;
struct wr_shelf_stream {
    buffer_t envelope, item;
    wr_book_t *records;
    unsigned seen, count, capacity, depth, array_depth, data_depth;
    bool string, escape, found, comma, expect_item;
    const char *error;
};

wr_shelf_stream_t *wr_shelf_stream_new(void) {
    return heap_caps_calloc(1, sizeof(wr_shelf_stream_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static bool append(buffer_t *buf, char c) {
    if (buf->len + 1 >= buf->cap) {
        size_t cap = buf->cap ? buf->cap * 2 : 2048;
        if (cap > 1024 * 1024) return false;
        char *p = heap_caps_realloc(buf->s, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!p) return false;
        buf->s = p;
        buf->cap = cap;
    }
    buf->s[buf->len++] = c;
    buf->s[buf->len] = 0;
    return true;
}

static bool key_before(const buffer_t *buf, const char *key) {
    size_t end = buf->len, n = strlen(key);
    while (end && isspace((unsigned char)buf->s[end-1])) --end;
    if (!end || buf->s[--end] != ':') return false;
    while (end && isspace((unsigned char)buf->s[end-1])) --end;
    return end >= n && !memcmp(buf->s + end - n, key, n);
}

static uint32_t number(const cJSON *value) {
    return cJSON_IsNumber(value) && value->valuedouble >= 0 && value->valuedouble <= UINT32_MAX
        ? (uint32_t)value->valuedouble : 0;
}

static bool consume(wr_shelf_stream_t *p) {
    if (++p->seen > WR_MAX_SHELF) { p->error = "书架书籍数量超出支持范围"; return false; }
    if (p->capacity == p->count) {
        unsigned cap = p->capacity ? p->capacity * 2 : 64;
        wr_book_t *books = heap_caps_realloc(p->records, cap * sizeof(*books), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!books) { p->error = "书架内存不足"; return false; }
        p->capacity = cap;
        p->records = books;
    }
    cJSON *item = cJSON_ParseWithOpts(p->item.s, NULL, true);
    if (!item) return false;
    wr_book_t *book = &p->records[p->count];
    memset(book, 0, sizeof(*book));
    if (wr_value(cJSON_GetObjectItemCaseSensitive(item,"bookId"),book->id,sizeof(book->id)) && wr_safe(book->id)) {
        wr_value(cJSON_GetObjectItemCaseSensitive(item,"title"),book->title,sizeof(book->title));
        wr_value(cJSON_GetObjectItemCaseSensitive(item,"author"),book->author,sizeof(book->author));
        if (!wr_value(cJSON_GetObjectItemCaseSensitive(item,"cover"),book->cover,sizeof(book->cover))) book->cover[0]=0;
        book->updated = number(cJSON_GetObjectItemCaseSensitive(item,"readUpdateTime"));
        book->words = number(cJSON_GetObjectItemCaseSensitive(item,"wordCount"));
        if (!book->words) book->words = number(cJSON_GetObjectItemCaseSensitive(item,"totalWords"));
        ++p->count;
    }
    cJSON_Delete(item);
    p->item.len = 0;
    return true;
}

// true stops the HTTP stream early on a parse error. The caller still verifies the envelope.
bool wr_shelf_chunk(const char *data, size_t size, void *context) {
    wr_shelf_stream_t *p = context;
    for (size_t j=0; j<size; ++j) {
        char c = data[j];
        if (!c) goto invalid;
        if (!p->string && p->array_depth && p->depth == p->array_depth) {
            if (isspace((unsigned char)c)) continue;
            if (c == ']' && !p->expect_item) {
                p->array_depth = 0;
            } else if (c == ',' && p->comma) {
                p->comma = false;
                p->expect_item = true;
                continue;
            } else if (c == '{' && !p->comma) {
                p->expect_item = false;
            } else goto invalid;
        }
        buffer_t *target = p->array_depth ? &p->item : &p->envelope;
        if (p->string) {
            if (p->escape) p->escape = false;
            else if (c == '\\') p->escape = true;
            else if (c == '"') p->string = false;
        } else if (c == '"') p->string = true;
        else if (c == '{' || c == '[') {
            if (p->depth >= 64) goto invalid;
            if (!p->array_depth && c == '{' && p->depth == 1 && key_before(target,"\"data\""))
                p->data_depth = 2;
            if (!p->array_depth && c == '[' && (p->depth == 1 || (p->depth == 2 && p->data_depth)) &&
                key_before(target,"\"books\"")) {
                if (p->found) goto invalid;
                p->array_depth = p->depth + 1;
                p->found = true;
            }
            ++p->depth;
        } else if (c == '}' || c == ']') {
            if (!p->depth) goto invalid;
            if (p->depth == p->data_depth) p->data_depth = 0;
            --p->depth;
        }
        if (!append(target,c)) { p->error = "书架数据过大或内存不足"; return true; }
        if (target == &p->item && p->depth == p->array_depth && !p->string) {
            if (c != '}' || !consume(p)) goto invalid;
            p->comma = true;
        }
    }
    return false;
invalid:
    if (!p->error) p->error = "书架数据解析失败";
    return true;
}

bool wr_shelf_finish(wr_shelf_stream_t *p, bool complete, bool *expired, wr_book_t **records, uint32_t *count) {
    cJSON *root = complete && !p->error && p->envelope.len && !p->depth && !p->string
                ? cJSON_ParseWithOpts(p->envelope.s, NULL, true) : NULL;
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "errcode");
    if (!error) error = cJSON_GetObjectItemCaseSensitive(root, "errCode");
    if ((cJSON_IsNumber(error) && error->valueint == -2012) ||
        (cJSON_IsString(error) && !strcmp(error->valuestring,"-2012"))) *expired = true;
    bool ok = cJSON_IsObject(root) && p->found && !*expired &&
        (!error || (cJSON_IsNumber(error) && error->valueint == 0) ||
         (cJSON_IsString(error) && !strcmp(error->valuestring, "0"))) && (!p->seen || p->count);
    if (ok) {
        *records = p->records;
        *count = p->count;
        p->records = NULL;
    } else if (complete) wr_error_set(p->error ? p->error : "书架响应无效，已保留原书架");
    cJSON_Delete(root);
    free(p->records);
    free(p->item.s);
    free(p->envelope.s);
    free(p);
    return ok;
}
