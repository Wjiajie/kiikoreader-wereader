#pragma once
#include "weread.h"
#include <stdio.h>
#include <string.h>

// The published rc113 record ends at updated. The newer layout appends words.
// Keep writing the file's existing width so either release can still read its cache.
enum { WR_RECORD_V1 = offsetof(wr_book_t, words), WR_RECORD_V2 = sizeof(wr_book_t) };
_Static_assert(WR_RECORD_V1 == 692 && WR_RECORD_V2 == 696, "version the WeRead index before changing fields");

static inline bool wr_record_read(FILE *f, size_t width, wr_book_t *book) {
    *book = (wr_book_t){0};
    if ((width != WR_RECORD_V1 && width != WR_RECORD_V2) || fread(book, width, 1, f) != 1) return false;
    return book->id[0] && memchr(book->id,0,sizeof(book->id)) &&
           memchr(book->title,0,sizeof(book->title)) && memchr(book->author,0,sizeof(book->author)) &&
           memchr(book->cover,0,sizeof(book->cover));
}

static inline size_t wr_record_width(FILE *f, long count) {
    long start = ftell(f);
    if (start < 0 || fseek(f, 0, SEEK_END)) return 0;
    long end = ftell(f);
    if (end < start || fseek(f, start, SEEK_SET)) return 0;
    size_t bytes = (size_t)(end - start);
    bool v1 = count >= 0 ? bytes == (size_t)count * WR_RECORD_V1 : bytes % WR_RECORD_V1 == 0;
    bool v2 = count >= 0 ? bytes == (size_t)count * WR_RECORD_V2 : bytes % WR_RECORD_V2 == 0;
    if (v1 && v2 && bytes) {
        // Ambiguous multiple of both sizes. Reject a shifted or malformed ID.
        for (int i=1; i<4 && v1 && v2; ++i) {
            for (int j=0; j<2; ++j) {
                size_t w = j ? WR_RECORD_V2 : WR_RECORD_V1;
                wr_book_t record;
                if (fseek(f, start + (long)(i*w), SEEK_SET)) return 0;
                bool valid = wr_record_read(f,w,&record) &&
                    strspn(record.id,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-~") == strlen(record.id);
                if (j) v2 = valid;
                else v1 = valid;
            }
        }
        if (fseek(f,start,SEEK_SET) || (v1 && v2)) return 0;
    }
    return v2 ? WR_RECORD_V2 : v1 ? WR_RECORD_V1 : 0;
}
