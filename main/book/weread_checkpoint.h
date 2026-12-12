#pragma once
#include "weread.h"
#include <stdio.h>

enum { WR_BOOK_FILE, WR_CENTRAL, WR_OPF, WR_NAV, WR_STREAMS, WR_CHAPTER = WR_STREAMS };
typedef struct {
    uint32_t version, library, toc, total, done, entries, next_image;
    char id[WR_ID];
    uint32_t length[WR_STREAMS], checksum;
} wr_checkpoint_t;

typedef struct {
    char dir[WR_PATH];
    FILE *stream[WR_STREAMS];
    wr_checkpoint_t state;
} wr_download_t;

bool wr_checkpoint_find(wr_download_t *task, uint32_t library, const char *id);
bool wr_checkpoint_open(wr_download_t *task, uint32_t library, const char *id,
                        uint32_t toc, unsigned total, bool *changed);
bool wr_checkpoint_save(wr_download_t *task, unsigned done, unsigned entries, unsigned next_image);
bool wr_checkpoint_close(wr_download_t *task);
bool wr_checkpoint_remove(uint32_t library, const char *id);
bool wr_download_path(const wr_download_t *task, unsigned file, char path[WR_PATH]);
