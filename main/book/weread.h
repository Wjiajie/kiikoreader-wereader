#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WR_ID 48
#define WR_PATH 288

typedef struct {
    char id[WR_ID], title[160], author[96], cover[384];
    uint32_t updated;
    uint32_t words; /* WeRead wordCount; 0 when unknown */
} wr_book_t;

typedef struct {
    char id[WR_ID], title[128];
    unsigned index;
} wr_chapter_t;

typedef enum { WR_LOGIN, WR_SYNC, WR_CACHE, WR_UPLOAD, WR_DOWNLOAD, WR_REPORT, WR_CHECK } wr_job_t;
typedef enum { WR_IDLE, WR_BUSY, WR_OK, WR_FAILED, WR_EXPIRED, WR_CANCELLED, WR_PAUSED, WR_CHANGED } wr_result_t;

typedef enum {
    WR_NET_OFFLINE, WR_NET_CONNECTING, WR_NET_ONLINE, WR_NET_RECONNECTING,
    WR_NET_NEED_SETUP, WR_NET_FAILED, WR_NET_IN_USE
} wr_network_t;
wr_network_t wr_network_ensure(void);
wr_network_t wr_network_state(void);
unsigned wr_network_generation(void);
void wr_network_tick(void);
void wr_network_cancel(void);
bool wr_online(void);
typedef struct {
    wr_job_t job;
    wr_result_t result;
    wr_network_t network;
    unsigned done, total;
    bool resumable;
    const char *message;
} wr_task_t;
wr_task_t wr_task_snapshot(void);
bool wr_cache_resume_info(const wr_book_t *book, unsigned *done, unsigned *total);
bool wr_cache_resume(const wr_book_t *book);
void wr_cache_pause(void);
bool wr_cache_discard(const wr_book_t *book);
bool wr_busy(void); /* true while a WeRead worker job has not published a result yet */
void wr_init(void);
bool wr_account(char id[WR_ID], uint32_t *today, uint64_t *total);
const char *wr_error_message(void);
const char *wr_result_message(void);
bool wr_logout(bool remove_books);
int wr_shelf_count(void);
bool wr_shelf_get(int index, wr_book_t *book);
bool wr_book_path(const wr_book_t *book, char path[WR_PATH]);
void wr_preview_request(const wr_book_t *book);
bool wr_cover_get(const wr_book_t *book, uint8_t *pixels);
bool wr_start(wr_job_t job, const wr_book_t *book, unsigned first, unsigned count);
wr_result_t wr_status(char *qr, size_t qr_size, unsigned *done, unsigned *total);
void wr_cancel(void);
bool wr_reporting_book(const char *path, wr_book_t *book);
void wr_reading_start(const char *path, bool enabled, int64_t now_ms);
void wr_reading_tick(bool active, int64_t now_ms);
void wr_reading_stop(bool close);
void wr_reading_display(bool scanning);
