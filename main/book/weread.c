#include "weread_internal.h"
#include "weread_checkpoint.h"
#include "weread_index.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "book_cover.h"
#include "book_epub.h"
#include "book_progress.h"
#include "book_title.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "read_pico_sd.h"
#include "read_pico_sd_access.h"
#include "read_pico_transfer.h"
#include "settings.h"

#define WR_INDEX WR_DIR "/shelf.bin"
#define WR_INDEX_TEMP WR_DIR "/shelf.part"
#define WR_CACHED WR_DIR "/cached.bin"
#define WR_CACHED_PREV WR_DIR "/cached.prev"
#define WR_CACHED_PART WR_DIR "/cached.part"
#define WR_SD_SCOPE(path) __attribute__((cleanup(read_pico_sd_access_scope_end))) \
    read_pico_sd_access_scope_t scope = read_pico_sd_access_scope(path)

typedef struct { char owner[WR_ID], token[384]; uint32_t library; } wr_account_t;
typedef struct { uint32_t day, today; uint64_t total; } wr_stats_t;
typedef struct { char owner[WR_ID]; uint32_t count; } wr_shelf_header_t;
typedef struct {
    wr_job_t kind;
    wr_book_t book;
    unsigned first, count;
} wr_work_t;
typedef struct {
    char book_id[WR_ID], owner[WR_ID];
    uint32_t library;
    unsigned seconds;
    unsigned failures;
    int64_t retry_at;
} wr_report_t;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
enum { WR_WORKER_STACK_BYTES = 16 * 1024, WR_HTTP_URL_BYTES = 2080 };
// 缓存和上报都会写闪存，任务栈必须位于内部 RAM。/ Both cache and report write flash, so the task stack must reside in internal RAM.
static DRAM_ATTR StackType_t s_worker_stack[WR_WORKER_STACK_BYTES / sizeof(StackType_t)];
static DRAM_ATTR StaticTask_t s_worker_tcb;
static TaskHandle_t s_worker;
static wr_work_t s_work;
static wr_report_t s_reports[8];
static bool s_work_pending;
static bool s_processing_report;
static bool s_reader_scanning;
static int64_t s_reader_scan_end;
/* Keep WeRead API and CDN image sessions separate. Sharing one client forces a
 * full TLS teardown on every host switch and makes illustrated-book caching crawl. */
typedef struct {
    esp_http_client_handle_t client;
    char host[128];
} wr_http_slot_t;
static wr_http_slot_t s_http_service;
static wr_http_slot_t s_http_media;
static struct {
    wr_report_t account_book;
    char chapter[WR_ID];
    wr_reader_t fields;
    int64_t expires;
} s_report_fields;
// Only the worker owns HTTP clients. Detach callbacks before releasing request storage.
typedef struct {
    char absolute[WR_HTTP_URL_BYTES];
    char redirected[WR_HTTP_URL_BYTES];
    char location[WR_HTTP_URL_BYTES];
    char current[WR_HTTP_URL_BYTES];
    char cookie_snapshot[1024];
    bool capture_service_cookies;
} wr_http_context_t;
static StaticSemaphore_t s_cookie_mutex_storage;
static SemaphoreHandle_t s_cookie_mutex;
/* 书架 / 已缓存索引是 UI 任务与 worker 任务共享的 PSRAM 指针。原先无锁，且
 * clear() 是非原子的 free + 置 NULL，两个任务会各自 free 同一块内存，把 TLSF
 * 空闲链写坏（表现为 heap_caps_check_integrity 遍历时算出垃圾块指针）。
 * 现在所有读写都串行化，并且只在持锁时换指针、在锁内读出副本。 */
static StaticSemaphore_t s_index_mutex_storage;
static SemaphoreHandle_t s_index_mutex;

static bool index_lock(void) {
    if (!s_index_mutex) {
        static bool warned;
        if (!warned) { warned = true; ESP_LOGE("WEREAD", "index mutex missing; shelf index unavailable"); }
        return false;
    }
    if (xSemaphoreTake(s_index_mutex, pdMS_TO_TICKS(10000)) != pdTRUE) {
        ESP_LOGW("WEREAD", "index lock timeout; skipping shelf index access");
        return false;
    }
    return true;
}

static void index_unlock(void) {
    if (s_index_mutex) (void)xSemaphoreGive(s_index_mutex);
}
static wr_result_t s_result;
static wr_job_t s_active_job;
static atomic_bool s_cancel, s_paused, s_changed;
static unsigned s_done, s_total;
static char s_qr[180];
static wr_account_t s_http_account;
/* In-memory shelf / cached-id snapshots avoid reopening SD indexes on every UI query. */
static wr_book_t *s_shelf_mem;
static unsigned s_shelf_mem_count;
static char s_shelf_mem_owner[WR_ID];
static char (*s_cached_ids)[WR_ID];
static unsigned s_cached_id_count;
static char s_cached_ids_owner[WR_ID];
static uint32_t s_cached_ids_library;
static char s_cookies[1024];
static _Atomic bool s_expired;
static _Atomic(const char *) s_error_message = "操作失败，请检查网络后重试";
static const char *s_result_message = "操作失败，请检查网络后重试";
/* 阅读会话归属于开书时的账号：统计与上报都用这份快照，切号后不会写到新账号。
 * A reading session belongs to the account that opened the book; reports and stats use
 * this snapshot so a later account switch can never bill the new account. */
static struct {
    wr_book_t book;
    char owner[WR_ID];
    uint32_t library;
    int64_t last;
    uint32_t ms;
    bool attached;
} s_reading;
static bool s_radio_held;

static void restore_session_cookie(void);
static bool wr_url_allowed(const char *url, bool service);
static bool cover_redirect_url(const char *current, const char *location,
                               char out[WR_HTTP_URL_BYTES]);
static void *json_alloc(size_t size);

const char *wr_error_message(void) { return atomic_load(&s_error_message); }
void wr_error_set(const char *message) { if (message && *message) atomic_store(&s_error_message, message); }
const char *wr_result_message(void) {
    portENTER_CRITICAL(&s_lock);
    const char *message = s_result_message;
    portEXIT_CRITICAL(&s_lock);
    return message;
}

static bool read_account(wr_account_t *account) {
    memset(account, 0, sizeof(*account));
    nvs_handle_t nvs;
    if (nvs_open("weread", NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t size = sizeof(*account);
    esp_err_t result = nvs_get_blob(nvs, "account", account, &size);
    nvs_close(nvs);
    return result == ESP_OK && size == sizeof(*account) &&
        memchr(account->owner, 0, sizeof(account->owner)) && memchr(account->token, 0, sizeof(account->token));
}

static bool save_account(const wr_account_t *account) {
    nvs_handle_t nvs;
    if (nvs_open("weread", NVS_READWRITE, &nvs) != ESP_OK) return false;
    esp_err_t result = nvs_set_blob(nvs, "account", account, sizeof(*account));
    if (result == ESP_OK) result = nvs_commit(nvs);
    nvs_close(nvs);
    return result == ESP_OK;
}

static void save_session_cookies(void) {
    if (!s_cookies[0]) return;
    nvs_handle_t nvs;
    if (nvs_open("weread", NVS_READWRITE, &nvs) != ESP_OK) return;
    if (nvs_set_str(nvs, "cookies", s_cookies) == ESP_OK) (void)nvs_commit(nvs);
    nvs_close(nvs);
}

static void cookie_lock(void) {
    if (s_cookie_mutex) (void)xSemaphoreTake(s_cookie_mutex, portMAX_DELAY);
}

static void cookie_unlock(void) {
    if (s_cookie_mutex) (void)xSemaphoreGive(s_cookie_mutex);
}

static bool clear_session_cookies(void) {
    nvs_handle_t nvs;
    if (nvs_open("weread", NVS_READWRITE, &nvs) != ESP_OK) return false;
    esp_err_t result = nvs_erase_key(nvs, "cookies");
    if (result == ESP_ERR_NVS_NOT_FOUND) result = ESP_OK;
    if (result == ESP_OK) result = nvs_commit(nvs);
    nvs_close(nvs);
    memset(s_cookies, 0, sizeof(s_cookies));
    return result == ESP_OK;
}

static bool session_cookie_has(const char *name) {
    const size_t length = strlen(name);
    for (const char *item = s_cookies; item && *item;) {
        while (*item == ' ') ++item;
        const char *end = strstr(item, "; ");
        if (!end) end = item + strlen(item);
        if ((size_t)(end - item) > length && item[length] == '=' && !memcmp(item, name, length)) return true;
        item = *end ? end + 2 : end;
    }
    return false;
}

static bool session_cookie_copy(const char *name, char *out, size_t size) {
    if (!out || !size) return false;
    out[0] = 0;
    const size_t length = strlen(name);
    for (const char *item = s_cookies; item && *item;) {
        while (*item == ' ') ++item;
        const char *end = strstr(item, "; ");
        if (!end) end = item + strlen(item);
        if ((size_t)(end - item) > length && item[length] == '=' && !memcmp(item, name, length)) {
            size_t value_length = (size_t)(end - item) - length - 1;
            if (!value_length || value_length >= size) return false;
            memcpy(out, item + length + 1, value_length);
            out[value_length] = 0;
            return true;
        }
        item = *end ? end + 2 : end;
    }
    return false;
}

static void stats_key(const char *owner, char key[15]) {
    uint64_t hash = UINT64_C(14695981039346656037);
    for (; *owner; ++owner) hash = (hash ^ (unsigned char)*owner) * UINT64_C(1099511628211);
    snprintf(key, 15, "s%013llx", (unsigned long long)(hash & UINT64_C(0xfffffffffffff)));
}

static uint32_t current_day(void) {
    time_t now = time(NULL);
    return now >= 1704067200 ? (uint32_t)((now + 8 * 3600) / 86400) : 0;
}

static wr_stats_t read_stats(nvs_handle_t nvs, const char *key) {
    wr_stats_t stats = {0};
    size_t size = sizeof(stats);
    if (nvs_get_blob(nvs, key, &stats, &size) != ESP_OK || size != sizeof(stats)) stats = (wr_stats_t){0};
    if (stats.day != current_day()) { stats.day = current_day(); stats.today = 0; }
    return stats;
}

bool wr_account(char id[WR_ID], uint32_t *today, uint64_t *total) {
    wr_account_t account;
    const bool logged_in = read_account(&account) && account.token[0];
    if (id) snprintf(id, WR_ID, "%s", account.owner);
    wr_stats_t stats = {0};
    nvs_handle_t nvs;
    if (account.owner[0] && (today || total) && nvs_open("weread", NVS_READONLY, &nvs) == ESP_OK) {
        char key[15];
        stats_key(account.owner, key);
        stats = read_stats(nvs, key);
        nvs_close(nvs);
    }
    if (today) *today = stats.today;
    if (total) *total = stats.total;
    return logged_in;
}

static bool add_stats(const char *owner, unsigned seconds) {
    char key[15];
    stats_key(owner, key);
    nvs_handle_t nvs;
    if (nvs_open("weread", NVS_READWRITE, &nvs) != ESP_OK) return false;
    wr_stats_t stats = read_stats(nvs, key);
    stats.today = seconds > UINT32_MAX-stats.today ? UINT32_MAX : stats.today+seconds;
    stats.total = seconds > UINT64_MAX-stats.total ? UINT64_MAX : stats.total+seconds;
    esp_err_t result = nvs_set_blob(nvs, key, &stats, sizeof(stats));
    if (result == ESP_OK) result = nvs_commit(nvs);
    nvs_close(nvs);
    return result == ESP_OK;
}

bool wr_safe(const char *value) {
    if (!value || !*value) return false;
    for (; *value; ++value) if (!isalnum((unsigned char)*value) && !strchr("-_.~", *value)) return false;
    return true;
}

bool wr_value(const cJSON *value, char *out, size_t size) {
    if (cJSON_IsString(value)) return strlcpy(out, value->valuestring, size) < size;
    if (!cJSON_IsNumber(value) || value->valuedouble < 0 || value->valuedouble > 9007199254740991.0) return false;
    int n = snprintf(out, size, "%.0f", value->valuedouble);
    return n > 0 && (size_t)n < size;
}

bool wr_cancelled(void) { return !s_processing_report && atomic_load(&s_cancel); }
void wr_cancel(void) { atomic_store(&s_cancel, true); }
void wr_cache_changed(void) { s_changed = true; }
void wr_cache_pause(void) {
    portENTER_CRITICAL(&s_lock);
    if (s_result == WR_BUSY && s_active_job == WR_CACHE) {
        s_paused = true;
        s_cancel = true;
    }
    portEXIT_CRITICAL(&s_lock);
}

bool wr_cache_resume_info(const wr_book_t *book, unsigned *done, unsigned *total) {
    wr_account_t account;
    if (!book || wr_busy() || !read_account(&account)) return false;
    WR_SD_SCOPE(WR_DIR);
    wr_download_t task;
    if (!scope.allowed || !wr_checkpoint_find(&task, account.library, book->id)) return false;
    if (done) *done = task.state.done;
    if (total) *total = task.state.total;
    return true;
}

bool wr_cache_discard(const wr_book_t *book) {
    wr_account_t account;
    if (!book || wr_busy() || !read_account(&account)) return false;
    WR_SD_SCOPE(WR_DIR);
    return scope.allowed && wr_checkpoint_remove(account.library, book->id);
}

bool wr_cache_resume(const wr_book_t *book) {
    return book && wr_start(WR_CACHE, book, 0, 0);
}

wr_task_t wr_task_snapshot(void) {
    portENTER_CRITICAL(&s_lock);
    wr_task_t task = {.job=s_active_job, .result=s_result, .done=s_done, .total=s_total,
        .message=s_result_message, .resumable=s_active_job == WR_CACHE && s_done > 0 &&
            s_result != WR_OK && s_result != WR_CHANGED};
    portEXIT_CRITICAL(&s_lock);
    task.network = wr_network_state();
    return task;
}

/* 阅读会话期间保持接收唤醒，退出时恢复原有省电策略。 */
static void radio_hold(bool on) {
    if (on == s_radio_held) return;
    if (read_pico_transfer_radio_hold(on) == ESP_OK || !on) s_radio_held = on;
}

static bool account_is(const char *owner, uint32_t library) {
    wr_account_t current;
    return read_account(&current) && current.token[0] &&
        !strcmp(current.owner, owner) && current.library == library;
}

bool wr_reader_fields_cached(const char *book, const char *chapter, wr_reader_t *reader) {
    if (!book || !chapter || !reader || s_report_fields.expires <= esp_timer_get_time() ||
        strcmp(s_http_account.owner, s_report_fields.account_book.owner) ||
        s_http_account.library != s_report_fields.account_book.library ||
        strcmp(book, s_report_fields.account_book.book_id) ||
        strcmp(chapter, s_report_fields.chapter)) return false;
    *reader = s_report_fields.fields;
    ESP_LOGI("WEREAD", "reader fields reused book=%s", book);
    return true;
}

static esp_err_t capture_cookie(esp_http_client_event_t *event) {
    wr_http_context_t *context = event->user_data;
    if (!context) return ESP_OK;
    if (event->event_id != HTTP_EVENT_ON_HEADER || !event->header_key || !event->header_value) return ESP_OK;
    if (!strcasecmp(event->header_key,"Location")) {
        size_t n = strnlen(event->header_value, WR_HTTP_URL_BYTES);
        if (n && n < WR_HTTP_URL_BYTES) {
            memcpy(context->location,event->header_value,n);
            context->location[n]=0;
            wr_heap_probe("cookie:location");
        }
        return ESP_OK;
    }
    if (strcasecmp(event->header_key,"Set-Cookie") ||
        !context->capture_service_cookies) return ESP_OK;
    const char *header = event->header_value;
    const char *equals = strchr(header,'=');
    if (!equals || strncmp(header,"wr_",3) || equals-header > 24) return ESP_OK;
    size_t key_len = equals-header, len = strcspn(header,";\r\n");
    if (len <= key_len+1 || len > 440) return ESP_OK;
    for (size_t i = 0; i < len; ++i) {
        if ((unsigned char)header[i] <= ' ' || (unsigned char)header[i] >= 127) return ESP_OK;
    }
    cookie_lock();
    char *p = s_cookies;
    while (*p) {
        char *end = strstr(p,"; ");
        if (!end) end = p+strlen(p);
        if ((size_t)(end-p) > key_len && p[key_len]=='=' && !strncmp(p,header,key_len)) {
            if (*end) memmove(p,end+2,strlen(end+2)+1);
            else if (p>s_cookies) p[-2]=0;
            else *p=0;
            break;
        }
        p = *end ? end+2 : end;
    }
    size_t used = strlen(s_cookies);
    if (used+len+3 <= sizeof(s_cookies)) {
        if (used) { memcpy(s_cookies+used,"; ",2); used+=2; }
        memcpy(s_cookies+used,header,len);
        s_cookies[used+len]=0;
        save_session_cookies();
    }
    wr_heap_probe("cookie:set-cookie");
    cookie_unlock();
    return ESP_OK;
}

static void http_slot_drop(wr_http_slot_t *slot) {
    if (!slot) return;
    if (slot->client) {
        esp_http_client_cleanup(slot->client);
        slot->client = NULL;
    }
    slot->host[0] = 0;
}

static void http_keepalive_drop(void) {
    http_slot_drop(&s_http_service);
    http_slot_drop(&s_http_media);
}

static bool http_url_host(const char *url, char host[128]) {
    if (!url || strncmp(url, "https://", 8)) return false;
    const char *start = url + 8;
    const char *end = strpbrk(start, "/?#");
    if (!end) end = start + strlen(start);
    size_t length = (size_t)(end - start);
    if (!length || length >= 128) return false;
    memcpy(host, start, length);
    host[length] = 0;
    return true;
}

static wr_http_slot_t *http_slot_for_host(const char *host, bool service) {
    (void)host;
    if (service) return &s_http_service;
    return &s_http_media;
}

static void restore_session_cookie(void) {
    cookie_lock();
    if (s_cookies[0]) { cookie_unlock(); return; }
    nvs_handle_t nvs;
    if (nvs_open("weread", NVS_READONLY, &nvs) == ESP_OK) {
        size_t size = sizeof(s_cookies);
        if (nvs_get_str(nvs, "cookies", s_cookies, &size) == ESP_OK && s_cookies[0]) {
            nvs_close(nvs);
            cookie_unlock();
            return;
        }
        nvs_close(nvs);
    }
    wr_account_t account;
    if (!read_account(&account) || !account.owner[0] || !account.token[0]) { cookie_unlock(); return; }
    /* CrossMux persists the same three WeRead cookies across reboot.  QR login
     * gives us the vid and skey; rebuild the durable pair before shelf calls. */
    snprintf(s_cookies, sizeof(s_cookies), "wr_vid=%s; wr_skey=%s", account.owner, account.token);
    cookie_unlock();
}

static bool wr_url_allowed(const char *url, bool service) {
    if (!url || strncmp(url,"https://",8)) return false;
    const char *host=url+8, *end=strpbrk(host,"/?#");
    if (!end) end=host+strlen(host);
    const char *port = memchr(host, ':', (size_t)(end-host));
    if (port) {
        if (end-port != 4 || memcmp(port, ":443", 4)) return false;
        end = port;
    }
    size_t n=(size_t)(end-host);
    if (!n || n>=128) return false;
    for (const char *p=host;p<end;++p)
        if (!isalnum((unsigned char)*p) && *p!='.' && *p!='-') return false;
    if (service) return n==strlen("weread.qq.com") && !strncasecmp(host,"weread.qq.com",n);
    static const char *const suffixes[]={".qq.com",".qpic.cn",".qlogo.cn",".myqcloud.com",".gfp.tencent-cloud.com"};
    for (size_t i=0;i<sizeof(suffixes)/sizeof(*suffixes);++i) {
        size_t suffix=strlen(suffixes[i]);
        if (n>suffix && !strncasecmp(end-suffix,suffixes[i],suffix)) return true;
    }
    return false;
}

static void log_rejected_image_url(const char *url) {
    const char *scheme = url ? strstr(url, "://") : NULL;
    const char *host = scheme ? scheme + 3 : (url ? url : "");
    const char *end = strpbrk(host, "/?#");
    if (!end) end = host + strlen(host);
    char safe_host[128];
    size_t length = (size_t)(end - host);
    if (length >= sizeof(safe_host)) length = sizeof(safe_host) - 1;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)host[i];
        safe_host[i] = (isalnum(c) || c == '.' || c == '-' || c == ':') ? (char)c : '?';
    }
    safe_host[length] = 0;
    ESP_LOGW("WEREAD", "image URL rejected scheme=%s host=%s length=%u",
             scheme ? (size_t)(scheme - url) == 5 ? "https" : (size_t)(scheme - url) == 4 ? "http" : "other" : "none",
             safe_host, (unsigned)(url ? strlen(url) : 0));
}

/* Resolve WeRead CDN redirects ourselves. ESP-IDF rejects HTTPS -> HTTP
 * redirects before callers can normalize them, while WeRead sometimes emits
 * exactly that URL form. Upgrade it to HTTPS, then apply the host allowlist. */
static bool cover_redirect_url(const char *current, const char *location,
                               char out[WR_HTTP_URL_BYTES]) {
    if (!current || !location || !*location) return false;
    char resolved[WR_HTTP_URL_BYTES];
    int n;
    if (!strncasecmp(location,"https://",8) || !strncasecmp(location,"http://",7)) {
        n=snprintf(resolved,sizeof(resolved),"%s",location);
    } else if (!strncmp(location,"//",2)) {
        n=snprintf(resolved,sizeof(resolved),"https:%s",location);
    } else {
        const char *authority_end=strpbrk(current+8,"/?#");
        if (!authority_end) authority_end=current+strlen(current);
        if (location[0]=='/') {
            n=snprintf(resolved,sizeof(resolved),"%.*s%s",(int)(authority_end-current),current,location);
        } else {
            const char *last=strrchr(current,'/');
            if (!last || last<authority_end) last=authority_end;
            n=snprintf(resolved,sizeof(resolved),"%.*s/%s",(int)(last-current),current,location);
        }
    }
    if (n<0 || (size_t)n>=sizeof(resolved)) return false;
    if (!strncmp(resolved,"http://",7)) {
        char *authority_end=strpbrk(resolved+7,"/?#");
        if (!authority_end) authority_end=resolved+strlen(resolved);
        char authority[256];
        size_t host_n=(size_t)(authority_end-(resolved+7));
        if (!host_n || host_n>=sizeof(authority)) return false;
        memcpy(authority,resolved+7,host_n); authority[host_n]=0;
        size_t keep=host_n;
        if (keep>3 && !strcmp(authority+keep-3,":80")) { keep-=3; authority[keep]=0; }
        n=snprintf(out,WR_HTTP_URL_BYTES,"https://%s%s",authority,authority_end);
    } else n=snprintf(out,WR_HTTP_URL_BYTES,"%s",resolved);
    return n>0 && (size_t)n<WR_HTTP_URL_BYTES;
}

void wr_reading_display(bool scanning) {
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    s_reader_scanning = scanning;
    if (!scanning) s_reader_scan_end = now;
    portEXIT_CRITICAL(&s_lock);
}

static bool report_display_busy(void) {
    portENTER_CRITICAL(&s_lock);
    bool busy = s_reader_scanning;
    portEXIT_CRITICAL(&s_lock);
    return busy;
}

/* Reuse one TLS session per host on the open/fetch/read path. perform() keep-alive
 * returned a non-2xx on device, so this stays on the verified streaming API.
 * esp_http_client_prepare() resets the request line, and a still-connected
 * client skips the handshake. */
static bool http_arm_stream(const char *url, wr_http_context_t *request, bool service,
                            const char *referer, const char *body, bool force_new,
                            wr_http_slot_t **slot_out, esp_http_client_handle_t *http_out,
                            bool *reused) {
    char host[128];
    if (!http_url_host(url, host)) return false;
    wr_http_slot_t *slot = http_slot_for_host(host, service);
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 16384)
        http_slot_drop(service ? &s_http_media : &s_http_service);
    if (force_new || (slot->client && strcasecmp(slot->host, host))) http_slot_drop(slot);
    if (reused) *reused = slot->client != NULL;
    if (slot->client && (esp_http_client_set_url(slot->client, url) != ESP_OK ||
                         esp_http_client_set_user_data(slot->client, request) != ESP_OK)) {
        http_slot_drop(slot);
        if (reused) *reused = false;
    }
    if (!slot->client) {
        esp_http_client_config_t config = {
            .url = url, .timeout_ms = service ? 30000 : 45000, .buffer_size = 4096, .buffer_size_tx = 2048,
            .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_redirect = true,
            .keep_alive_enable = true, .keep_alive_idle = 30, .keep_alive_interval = 10,
            .keep_alive_count = 4, .user_agent = WR_AGENT,
            .event_handler = capture_cookie, .user_data = request,
        };
        slot->client = esp_http_client_init(&config);
        if (!slot->client) return false;
        snprintf(slot->host, sizeof(slot->host), "%s", host);
    }
    esp_http_client_handle_t http = slot->client;
    esp_http_client_delete_all_headers(http);
    esp_http_client_set_method(http, body ? HTTP_METHOD_POST : HTTP_METHOD_GET);
    esp_http_client_set_header(http, "User-Agent", WR_AGENT);
    esp_http_client_set_header(http, "Host", host);
    esp_http_client_set_header(http, "Connection", "keep-alive");
    esp_http_client_set_header(http, "Accept-Encoding", "identity");
    esp_http_client_set_header(http, "Referer", referer ? referer : WR_HOST "/");
    if (service) {
        esp_http_client_set_header(http, "Accept", "application/json, text/plain, */*");
        esp_http_client_set_header(http, "Origin", WR_HOST);
        if (request->cookie_snapshot[0])
            esp_http_client_set_header(http, "Cookie", request->cookie_snapshot);
    }
    if (body) esp_http_client_set_header(http, "Content-Type", "application/json;charset=UTF-8");
    *slot_out = slot;
    *http_out = http;
    return true;
}

// The control task polls STA. Wait without consuming chapter retries or restarting the radio here.
static bool wait_for_link(void) {
    static unsigned last_generation;
    unsigned generation = wr_network_generation();
    if (generation != last_generation) {
        http_keepalive_drop();
        last_generation = generation;
    }
    if (wr_online()) return true;
    http_keepalive_drop();
    if (s_processing_report || s_active_job == WR_CHECK) return false;
    int64_t until = esp_timer_get_time() + 61000000;
    while (!wr_cancelled() && esp_timer_get_time() < until) {
        wr_network_t state = wr_network_state();
        if (state != WR_NET_RECONNECTING && state != WR_NET_ONLINE && state != WR_NET_CONNECTING) break;
        if (wr_online()) return true;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

static char *http_request(const char *url, const char *body, const char *referer, size_t limit,
                          size_t *length, wr_http_chunk_fn chunk, void *context,
                          bool *fields_received, bool *post_started) {
    const int64_t request_started_us = esp_timer_get_time();
    wr_heap_probe("http_request:enter");
    if (wr_cancelled()) { s_error_message = "操作已取消"; return NULL; }
    if (!wait_for_link()) { wr_error_set("网络已中断，请重新连接后重试"); return NULL; }
    if (url[0] == '/') restore_session_cookie();
    wr_http_context_t *request = heap_caps_calloc(1, sizeof(*request), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!request) { s_error_message = "内存不足，无法创建微信读书请求"; return NULL; }
    char *absolute = request->absolute;
    const bool service = url[0] == '/';
    request->capture_service_cookies = service;
    bool upgrade = !service && !strncmp(url, "http://", 7);
    const char *prefix = service ? WR_HOST : upgrade ? "https://" : "";
    int url_size = snprintf(absolute, WR_HTTP_URL_BYTES, "%s%s", prefix, upgrade ? url + 7 : url);
    if (url_size < 0 || url_size >= WR_HTTP_URL_BYTES) {
        s_error_message = "微信读书请求地址过长";
        free(request);
        wr_heap_probe("http_request:url_too_long");
        return NULL;
    }
    if (!wr_url_allowed(absolute, service)) {
        log_rejected_image_url(absolute);
        s_error_message="微信读书图片地址不受支持";
        free(request);
        wr_heap_probe("http_request:url_rejected");
        return NULL;
    }
    for (const char *p = absolute; *p; ++p) if ((unsigned char)*p <= ' ' || *p == '\\') { free(request); wr_heap_probe("http_request:url_badchar"); return NULL; }
    cookie_lock();
    memcpy(request->cookie_snapshot, s_cookies, sizeof(request->cookie_snapshot));
    request->cookie_snapshot[sizeof(request->cookie_snapshot)-1] = 0;
    cookie_unlock();
    wr_http_slot_t *stream_slot = NULL;
    esp_http_client_handle_t http = NULL;
    bool stream_reused = false;
    if (!http_arm_stream(absolute, request, service, referer, body, false,
                         &stream_slot, &http, &stream_reused)) {
        s_error_message = "无法创建网络请求";
        free(request);
        wr_heap_probe("http_request:arm_failed");
        return NULL;
    }
    char *data = NULL;
    size_t used = 0, capacity = 0;
    int64_t scan_wait_until = 0;
    int64_t reader_deadline = chunk && s_processing_report ? esp_timer_get_time() + 90000000 : 0;
    bool complete = false;
    bool allocation_failed = false, read_failed = false;
    // 提前声明：open 失败会 goto cleanup，那里要读 code 决定提示语。
    // Declared up front: the open failure jumps to cleanup, which reads code to pick a message.
    int code = 0;
    int body_size = body ? (int)strlen(body) : 0;
    int64_t declared = -1;
    snprintf(request->current, sizeof(request->current), "%s", absolute);
    for (unsigned redirects = 0;;) {
        request->location[0]=0;
        int64_t open_start = esp_timer_get_time();
        esp_err_t open_error = esp_http_client_open(http, body_size);
        if (open_error != ESP_OK && stream_reused) {
            ESP_LOGW("WEREAD", "HTTP reused open failed endpoint=%s err=%s; opening a new session",
                     service ? "api" : "media", esp_err_to_name(open_error));
            http_slot_drop(stream_slot);
            stream_slot = NULL;
            http = NULL;
            stream_reused = false;
            if (http_arm_stream(request->current, request, service, referer, body_size ? body : NULL,
                                true, &stream_slot, &http, &stream_reused))
                open_error = esp_http_client_open(http, body_size);
            else open_error = ESP_FAIL;
        }
        if (open_error != ESP_OK) {
            s_error_message = "微信读书网络连接失败，请检查 Wi-Fi 后重试";
            int tls_code = 0, tls_flags = 0;
            esp_err_t tls_error = http ? esp_http_client_get_and_clear_last_tls_error(http, &tls_code, &tls_flags) : ESP_FAIL;
            ESP_LOGW("WEREAD", "HTTP open failed endpoint=%s err=%s ms=%lld tls=%s code=%d flags=0x%x internal=%u largest=%u",
                     service ? "api" : "media", esp_err_to_name(open_error), (long long)((esp_timer_get_time()-open_start)/1000),
                     esp_err_to_name(tls_error), tls_code, (unsigned)tls_flags,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            goto cleanup;
        }
        if (post_started && body_size) *post_started = true;
        for (int sent = 0; sent < body_size;) {
            int n = esp_http_client_write(http, body + sent, body_size - sent);
            if (n <= 0) { s_error_message = "网络请求发送失败"; goto cleanup; }
            sent += n;
        }
        declared = esp_http_client_fetch_headers(http);
        code = esp_http_client_get_status_code(http);
        ESP_LOGI("WEREAD", "HTTP %s code=%d declared=%lld chunked=%d", service ? "api" : "media", code, (long long)declared,
                 (int)esp_http_client_is_chunked_response(http));
        bool redirect = code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
        char *redirected = request->redirected;
        if (!redirect) break;
        if (redirects >= 5) { s_error_message="微信读书封面重定向次数过多"; goto cleanup; }
        if (!service) {
            if (!cover_redirect_url(request->current,request->location,redirected)) {
                ESP_LOGW("WEREAD","cover redirect invalid location");
                s_error_message = "微信读书图片重定向地址不受支持";
                goto cleanup;
            }
            if (!wr_url_allowed(redirected,false) || esp_http_client_set_url(http,redirected)!=ESP_OK) {
                ESP_LOGW("WEREAD","cover redirect target rejected");
                s_error_message = "微信读书图片重定向地址不受支持";
                goto cleanup;
            }
        } else {
            if (esp_http_client_set_redirection(http) != ESP_OK ||
                esp_http_client_get_url(http,redirected,WR_HTTP_URL_BYTES) != ESP_OK) {
                s_error_message="微信读书接口重定向失败";
                goto cleanup;
            }
        }
        if (!wr_url_allowed(redirected, service)) {
            ESP_LOGW("WEREAD","redirect target rejected service=%d",service);
            s_error_message = "微信读书图片重定向地址不受支持";
            goto cleanup;
        }
        ESP_LOGI("WEREAD", "HTTP redirect service=%d", service);
        snprintf(request->current,sizeof(request->current),"%s",redirected);
        if (stream_slot) {
            char redirected_host[128];
            if (http_url_host(redirected, redirected_host))
                snprintf(stream_slot->host, sizeof(stream_slot->host), "%s", redirected_host);
        }
        if (code == 301 || code == 302 || code == 303) {
            body_size = 0;
            esp_http_client_set_method(http, HTTP_METHOD_GET);
        }
        esp_http_client_close(http);
        ++redirects;
    }
    if (service && (code == 401 || code == 403)) { s_expired = true; s_error_message = "登录已失效，请重新扫码"; }
    else if (code < 200 || code >= 300) s_error_message = "微信读书接口返回错误";
    if ((declared < 0 && !esp_http_client_is_chunked_response(http)) ||
        (declared > 0 && (uint64_t)declared > limit) || code != 200) goto cleanup;
    if (declared < 0) declared = 0;
    while (!wr_cancelled()) {
        if (chunk) {
            if (reader_deadline && esp_timer_get_time() >= reader_deadline) {
                ESP_LOGW("WEREAD", "report reader response deadline bytes=%u", (unsigned)used);
                goto cleanup;
            }
            if (s_processing_report && report_display_busy()) {
                if (!scan_wait_until) scan_wait_until = esp_timer_get_time() + 3000000;
                if (esp_timer_get_time() >= scan_wait_until) {
                    ESP_LOGI("WEREAD", "reader fields deferred during display scan bytes=%u", (unsigned)used);
                    goto cleanup;
                }
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            scan_wait_until = 0;
            if (!data) {
                data = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!data) { allocation_failed = true; goto cleanup; }
            }
            size_t remaining = limit - used;
            if (!remaining) break;
            int n = esp_http_client_read(http, data, (int)(remaining < 2048 ? remaining : 2048));
            if (n < 0 || n > 2048 || (size_t)n > remaining) { read_failed = true; goto cleanup; }
            used += (size_t)n;
            if (n && chunk(data, (size_t)n, context)) {
                *fields_received = true;
                break;
            }
            if (!n || esp_http_client_is_complete_data_received(http)) {
                complete = esp_http_client_is_complete_data_received(http);
                break;
            }
            if (s_processing_report) vTaskDelay(1);
            continue;
        }
        if (used == capacity) {
            if (used == limit) { complete = esp_http_client_is_complete_data_received(http); break; }
            size_t next = capacity ? capacity * 2 : declared ? (size_t)declared : 4096;
            if (next > limit) next = limit;
            char *grown = heap_caps_realloc(data, next + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!grown) { allocation_failed = true; goto cleanup; }
            data = grown;
            capacity = next;
        }
        size_t want = capacity - used;
        if (want > 16384) want = 16384;
        int n = esp_http_client_read(http, data + used, (int)want);
        if (n < 0 || (size_t)n > want) { read_failed = true; goto cleanup; }
        used += (size_t)n;
        if (n > 0 && (used / 32768u) != ((used - (size_t)n) / 32768u)) vTaskDelay(1);
        if (!n || esp_http_client_is_complete_data_received(http)) {
            complete = esp_http_client_is_complete_data_received(http);
            break;
        }
    }
cleanup:
    if (stream_slot && stream_slot->client) {
        bool hold = complete && code == 200 && !wr_cancelled() &&
                    esp_http_client_is_persistent_connection(stream_slot->client);
        if (hold) {
            (void)esp_http_client_set_user_data(stream_slot->client, NULL);
            (void)esp_http_client_clear_response_buffer(stream_slot->client);
        } else http_slot_drop(stream_slot);
    }
    free(request);
    wr_heap_probe("http_request:cleanup");
    if (chunk && (complete || *fields_received) && !wr_cancelled()) {
        *fields_received = true;
        ESP_LOGI("WEREAD", "stream bytes=%u complete=%d", (unsigned)used, complete);
        free(data);
        return NULL;
    }
    if (!complete || !data || wr_cancelled()) {
        if (allocation_failed) s_error_message = "内存不足，无法接收微信读书响应";
        else if (read_failed) s_error_message = "读取微信读书响应失败";
        else if (wr_cancelled()) s_error_message = "操作已取消";
        else if (code != 200) { /* Preserve the more specific HTTP/authentication message. */ }
        else s_error_message = "微信读书响应未完整接收";
        ESP_LOGW("WEREAD", "HTTP read failed endpoint=%s complete=%d bytes=%u", service ? "api" : "media", (int)complete, (unsigned)used);
        free(data); return NULL;
    }
    data[used] = 0;
    ESP_LOGI("WEREAD", "HTTP complete endpoint=%s bytes=%u elapsed_ms=%lld connection_reused=%d", service ? "api" : "media", (unsigned)used,
             (long long)((esp_timer_get_time()-request_started_us)/1000), (int)stream_reused);
    if (length) *length = used;
    return data;
}

char *wr_http(const char *url, const char *body, const char *referer, size_t limit, size_t *length) {
    unsigned before = wr_network_generation();
    char *out = http_request(url, body, referer, limit, length, NULL, NULL, NULL, NULL);
    // Only repeat reads. A failed submission may already have reached the server.
    bool read_only = !body || !strncmp(url, "/web/book/chapter/", 18) || !strcmp(url, "/web/book/chapterInfos");
    if (!out && read_only && !s_processing_report && !s_expired && !wr_cancelled() &&
        (!wr_online() || before != wr_network_generation()) && wait_for_link())
        out = http_request(url, body, referer, limit, length, NULL, NULL, NULL, NULL);
    return out;
}

bool wr_http_reader_fields(const char *url, size_t limit, wr_http_chunk_fn chunk, void *context) {
    bool received = false;
    http_request(url, NULL, WR_HOST "/", limit, NULL, chunk, context, &received, NULL);
    return received;
}

char *wr_http_report(const char *body, const char *referer, bool *post_started) {
    return http_request("/web/book/read", body, referer, 16384, NULL, NULL, NULL, NULL, post_started);
}

static void *json_alloc(size_t size) { return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }

static bool renew_session(void) {
    if (!session_cookie_has("wr_rt")) {
        ESP_LOGW("WEREAD", "session renewal unavailable refresh_cookie=0");
        return false;
    }
    static const char body[] = "{\"rq\":\"%2Fweb%2Fbook%2Fread\",\"ql\":false}";
    ESP_LOGI("WEREAD", "session renewal start refresh_cookie=1");
    s_expired = false;
    char *raw = wr_http("/web/login/renewal", body, NULL, 16384, NULL);
    if (!raw) {
        ESP_LOGW("WEREAD", "session renewal network/http failure expired=%d", s_expired);
        return false;
    }
    cJSON *json = cJSON_ParseWithOpts(raw, NULL, true);
    free(raw);
    if (!json) {
        wr_error_set("登录续期响应无效，请稍后重试");
        ESP_LOGW("WEREAD", "session renewal response parse failed");
        return false;
    }
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(json, "data");
    if (!cJSON_IsObject(data)) data = json;
    const cJSON *success = cJSON_GetObjectItemCaseSensitive(data, "succeed");
    if (!success) success = cJSON_GetObjectItemCaseSensitive(json, "succeed");
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(json, "errcode");
    if (!error) error = cJSON_GetObjectItemCaseSensitive(json, "errCode");
    const bool no_error = !error || (cJSON_IsNumber(error) && error->valueint == 0) ||
        (cJSON_IsString(error) && !strcmp(error->valuestring, "0"));
    const bool succeeded = cJSON_IsTrue(success) || (cJSON_IsNumber(success) && success->valueint == 1) ||
        (cJSON_IsString(success) && (!strcmp(success->valuestring, "1") || !strcmp(success->valuestring, "true")));
    bool ok = no_error && succeeded;
    cJSON_Delete(json);
    if (!ok) {
        s_expired = true;
        ESP_LOGW("WEREAD", "session renewal rejected");
        return false;
    }
    char token[sizeof(s_http_account.token)];
    if (s_http_account.token[0] && session_cookie_copy("wr_skey", token, sizeof(token)) &&
        strcmp(s_http_account.token, token)) {
        memcpy(s_http_account.token, token, sizeof(s_http_account.token));
        (void)save_account(&s_http_account);
    }
    s_expired = false;
    ESP_LOGI("WEREAD", "session renewal confirmed refresh_cookie=%d", session_cookie_has("wr_rt"));
    return true;
}

static cJSON *wr_json_limit(const char *url, const char *body, size_t limit) {
    for (unsigned attempt = 0; attempt < 2 && !wr_cancelled(); ++attempt) {
        char *data = wr_http(url, body, NULL, limit, NULL);
        if (!data) {
            if (attempt == 0 && s_expired && renew_session()) continue;
            return NULL;
        }
        // cJSON hooks are global; the other firmware clients can parse concurrently.
        cJSON *json = cJSON_ParseWithOpts(data, NULL, true);
        free(data);
        if (!json) { s_error_message = "书架数据解析失败"; return NULL; }
        const cJSON *error = cJSON_GetObjectItemCaseSensitive(json, "errcode");
        if (!error) error = cJSON_GetObjectItemCaseSensitive(json, "errCode");
        if ((cJSON_IsNumber(error) && error->valueint == -2012) ||
            (cJSON_IsString(error) && !strcmp(error->valuestring, "-2012"))) s_expired = true;
        if (s_expired) {
            cJSON_Delete(json);
            if (attempt == 0 && renew_session()) continue;
            if (s_expired) wr_error_set("登录已失效，请重新扫码");
            return NULL;
        }
        return json;
    }
    return NULL;
}

cJSON *wr_json(const char *url, const char *body) {
    return wr_json_limit(url, body, 3 * 1024 * 1024);
}

static void shelf_mem_clear_locked(void) {
    free(s_shelf_mem);
    s_shelf_mem = NULL;
    s_shelf_mem_count = 0;
    s_shelf_mem_owner[0] = 0;
}

static void cached_ids_clear_locked(void) {
    free(s_cached_ids);
    s_cached_ids = NULL;
    s_cached_id_count = 0;
    s_cached_ids_owner[0] = 0;
    s_cached_ids_library = 0;
}

static void indexes_mem_clear(void) {
    if (!index_lock()) return;
    shelf_mem_clear_locked();
    cached_ids_clear_locked();
    index_unlock();
}

static int cached_id_cmp(const void *a, const void *b) {
    return strncmp((const char *)a, (const char *)b, WR_ID);
}

static FILE *open_shelf(const char *owner, wr_shelf_header_t *header, size_t *width) {
    if (!read_pico_sd_io_ready() || !owner[0]) return NULL;
    FILE *file = fopen(WR_INDEX, "rb");
    if (!file) file = fopen(WR_DIR "/shelf.prev", "rb");
    if (!file) return NULL;
    if (fread(header, sizeof(*header), 1, file) != 1 ||
        strncmp(header->owner, owner, sizeof(header->owner)) || header->count > WR_MAX_SHELF ||
        !(*width = wr_record_width(file,header->count))) {
        /* Layout mismatch or corrupt: ignore without deleting. Sync will rewrite. */
        ESP_LOGW("WEREAD", "shelf index layout mismatch; ignoring stale shelf.bin");
        fclose(file);
        /* 唯一调用者 ensure_shelf_mem_locked 已经清过内存索引；这里不再碰共享指针，
         * 因为 open_shelf 也会在未持锁的上下文被调用。 */
        return NULL;
    }
    return file;
}

static bool owned_path(const char *owner, const char *id, char path[WR_PATH]) {
    if (!wr_safe(owner) || !wr_safe(id)) return false;
    wr_account_t account;
    if (!read_account(&account) || strcmp(account.owner,owner)) return false;
    // 直接落在书架根目录：放子目录会被扫描登记成「分类」，缓存完还要多点一层。
    // Land on the shelf root: a subdirectory turns into a shelf category and hides the book.
    const char *root = app_settings_books_dir();
    int n = snprintf(path, WR_PATH, "%s/wr-%08lx+%s.epub", root, (unsigned long)account.library, id);
    return n > 0 && n < WR_PATH;
}

static FILE *open_cached(const char *owner, const char *mode, size_t *width) {
    FILE *file = fopen(WR_CACHED, mode);
    if (!file && errno == ENOENT) file = fopen(WR_CACHED_PREV, mode);
    if (!file) return NULL;
    wr_account_t account;
    uint32_t library;
    if (!read_account(&account) || strcmp(account.owner, owner) ||
        fread(&library, sizeof(library), 1, file) != 1 || library != account.library) {
        fclose(file);
        return NULL;
    }
    *width = wr_record_width(file,-1);
    if (!*width) { fclose(file); errno = EINVAL; return NULL; }
    return file;
}

static bool ensure_cached_ids_locked(const char *owner) {
    wr_account_t account;
    if (!owner[0] || !read_account(&account) || strcmp(account.owner, owner)) {
        cached_ids_clear_locked();
        return false;
    }
    if (!strcmp(s_cached_ids_owner, owner) && s_cached_ids_library == account.library)
        return true;
    cached_ids_clear_locked();
    size_t width;
    FILE *file = open_cached(owner, "rb", &width);
    if (!file) {
        /* Missing or unreadable index → empty set for this owner (avoid reopening per book). */
        snprintf(s_cached_ids_owner, sizeof(s_cached_ids_owner), "%s", owner);
        s_cached_ids_library = account.library;
        return true;
    }
    wr_book_t item;
    unsigned count = 0;
    while (count < WR_MAX_SHELF && wr_record_read(file, width, &item)) ++count;
    if (ferror(file)) { fclose(file); cached_ids_clear_locked(); return false; }
    if (!count) {
        fclose(file);
        snprintf(s_cached_ids_owner, sizeof(s_cached_ids_owner), "%s", owner);
        s_cached_ids_library = account.library;
        return true;
    }
    char (*ids)[WR_ID] = json_alloc((size_t)count * sizeof(*ids));
    if (!ids) { fclose(file); return false; }
    if (fseek(file, (long)sizeof(uint32_t), SEEK_SET)) { free(ids); fclose(file); return false; }
    for (unsigned i = 0; i < count; ++i) {
        if (!wr_record_read(file, width, &item)) { free(ids); fclose(file); return false; }
        memcpy(ids[i], item.id, WR_ID);
    }
    fclose(file);
    qsort(ids, count, sizeof(*ids), cached_id_cmp);
    s_cached_ids = ids;
    s_cached_id_count = count;
    snprintf(s_cached_ids_owner, sizeof(s_cached_ids_owner), "%s", owner);
    s_cached_ids_library = account.library;
    return true;
}

static bool cached_record(const char *owner, const char *id) {
    if (!id || !id[0]) return false;
    if (!index_lock()) return false;
    bool found = ensure_cached_ids_locked(owner) && s_cached_id_count &&
                 bsearch(id, s_cached_ids, s_cached_id_count, sizeof(*s_cached_ids), cached_id_cmp) != NULL;
    index_unlock();
    return found;
}

static bool remember_cached(const wr_book_t *book) {
    if (cached_record(s_http_account.owner, book->id)) return true;
    size_t width = WR_RECORD_V2;
    FILE *src = open_cached(s_http_account.owner, "rb", &width);
    if (!src && (errno != ENOENT || !access(WR_CACHED, F_OK) || !access(WR_CACHED_PREV, F_OK))) return false;
    FILE *dst = fopen(WR_CACHED_PART, "wb");
    bool ok = dst && fwrite(&s_http_account.library, sizeof(s_http_account.library), 1, dst) == 1;
    if (src) {
        wr_book_t old;
        while (ok && wr_record_read(src, width, &old)) ok = fwrite(&old, width, 1, dst) == 1;
        ok = ok && feof(src) && !ferror(src);
        if (fclose(src)) ok = false;
    }
    ok = ok && fwrite(book, width, 1, dst) == 1 && !fflush(dst) && !fsync(fileno(dst));
    if (dst && fclose(dst)) ok = false;
    if (ok && index_lock()) {
        // FAT rename cannot replace a file. A reset between renames leaves a readable .prev.
        if (!access(WR_CACHED, F_OK))
            ok = (!unlink(WR_CACHED_PREV) || errno == ENOENT) && !rename(WR_CACHED, WR_CACHED_PREV);
        if (ok) ok = !rename(WR_CACHED_PART, WR_CACHED);
        if (ok) {
            cached_ids_clear_locked();
            unlink(WR_CACHED_PREV);
        }
        index_unlock();
    } else ok = false;
    if (!ok) unlink(WR_CACHED_PART);
    return ok;
}

bool wr_book_path(const wr_book_t *book, char path[WR_PATH]) {
    char owner[WR_ID];
    wr_account(owner, NULL, NULL);
    if (!owned_path(owner, book->id, path)) return false;
    WR_SD_SCOPE(path);
    struct stat st;
    return scope.allowed && cached_record(owner, book->id) &&
           stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static bool ensure_shelf_mem_locked(const char *owner) {
    if (!owner[0]) { shelf_mem_clear_locked(); return false; }
    if (!strcmp(s_shelf_mem_owner, owner)) return true;
    shelf_mem_clear_locked();
    wr_shelf_header_t header;
    size_t width;
    FILE *file = open_shelf(owner, &header, &width);
    if (!file) return false;
    if (!header.count) {
        fclose(file);
        snprintf(s_shelf_mem_owner, sizeof(s_shelf_mem_owner), "%s", owner);
        return true;
    }
    wr_book_t *books = json_alloc((size_t)header.count * sizeof(*books));
    if (!books) { fclose(file); return false; }
    for (unsigned j=0; j<header.count; ++j) if (!wr_record_read(file, width, &books[j]) || !wr_safe(books[j].id)) {
        free(books);
        fclose(file);
        return false;
    }
    fclose(file);
    s_shelf_mem = books;
    s_shelf_mem_count = header.count;
    snprintf(s_shelf_mem_owner, sizeof(s_shelf_mem_owner), "%s", owner);
    return true;
}

static int visible_shelf_locked(int requested, wr_book_t *book, const char *owner, bool logged) {
    if (logged) {
        if (!ensure_shelf_mem_locked(owner)) return 0;
        if (requested < 0) return (int)s_shelf_mem_count;
        if (requested >= (int)s_shelf_mem_count || !book) return 0;
        *book = s_shelf_mem[requested];
        return 1;
    }
    size_t width;
    FILE *file = open_cached(owner, "rb", &width);
    if (!file) return 0;
    wr_book_t record;
    char path[WR_PATH];
    struct stat st;
    bool found = false;
    int result = 0;
    for (unsigned i = 0; i < WR_MAX_SHELF && wr_record_read(file, width, &record); ++i) {
        if (!owned_path(owner, record.id, path) || stat(path, &st) || st.st_size <= 0) continue;
        if (requested == result) { *book = record; found = true; break; }
        ++result;
    }
    fclose(file);
    if (requested >= 0) return found;
    return result;
}

static int visible_shelf(int requested, wr_book_t *book) {
    WR_SD_SCOPE(WR_DIR);
    if (!scope.allowed) return 0;
    char owner[WR_ID];
    bool logged = wr_account(owner, NULL, NULL);
    if (!index_lock()) return 0;
    int result = visible_shelf_locked(requested, book, owner, logged);
    index_unlock();
    return result;
}

int wr_shelf_count(void) { return visible_shelf(-1, NULL); }
bool wr_shelf_get(int index, wr_book_t *book) { return index >= 0 && visible_shelf(index, book) == 1; }

static bool cover_path(const char *owner, const wr_book_t *book, char out[WR_PATH]) {
    if (!wr_safe(owner) || !wr_safe(book->id)) return false;
    return snprintf(out, WR_PATH, WR_DIR "/%s+%s.gray", owner, book->id) < WR_PATH;
}

bool wr_cover_get(const wr_book_t *book, uint8_t *pixels) {
    char owner[WR_ID], path[WR_PATH];
    wr_account(owner, NULL, NULL);
    if (!cover_path(owner, book, path)) return false;
    WR_SD_SCOPE(path);
    if (!scope.allowed) return false;
    struct stat st;
    if (stat(path, &st) || st.st_size != BOOK_COVER_W * BOOK_COVER_H) return false;
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    bool ok = fread(pixels, BOOK_COVER_W * BOOK_COVER_H, 1, file) == 1;
    fclose(file);
    return ok;
}

static bool ensure_directory(const char *path) {
    struct stat st;
    if (stat(path,&st)==0) {
        if (S_ISDIR(st.st_mode)) return true;
        errno = ENOTDIR;
        return false;
    }
    if (errno!=ENOENT) return false;
    for (unsigned attempt=0;attempt<3;++attempt) {
        if (mkdir(path,0775)==0) return true;
        int saved=errno;
        if (stat(path,&st)==0 && S_ISDIR(st.st_mode)) return true;
        if (saved!=EBUSY && saved!=EAGAIN && saved!=EINTR && saved!=ENOENT) { errno=saved; return false; }
        vTaskDelay(pdMS_TO_TICKS(40u*(attempt+1)));
    }
    return stat(path,&st)==0 && S_ISDIR(st.st_mode);
}

static void remove_previews(const char *owner) {
    if (!wr_safe(owner)) return;
    DIR *dir = opendir(WR_DIR);
    if (!dir) return;
    char prefix[WR_ID+2], path[WR_PATH];
    size_t prefix_size = snprintf(prefix,sizeof(prefix),"%s+",owner);
    struct dirent *item;
    while ((item = readdir(dir))) {
        size_t n = strlen(item->d_name);
        if (n > prefix_size+5 && !memcmp(item->d_name,prefix,prefix_size) && !strcmp(item->d_name+n-5,".gray") &&
            snprintf(path,sizeof(path),WR_DIR "/%s",item->d_name) < sizeof(path)) unlink(path);
    }
    closedir(dir);
}

static bool write_file(const char *path, const void *data, size_t size) {
    FILE *file = fopen(path, "wb");
    if (!file) return false;
    (void)setvbuf(file, NULL, _IOFBF, 4096);
    bool ok = fwrite(data, 1, size, file) == size && !fflush(file) && !fsync(fileno(file));
    if (fclose(file)) ok = false;
    if (!ok) unlink(path);
    return ok;
}

static bool preview_from_epub(const char *path, uint8_t *pixels) {
    uint8_t *data = NULL;
    size_t size;
    bool png;
    bool ok = book_epub_cover_bounded(path,&data,&size,&png,2*1024*1024) == ESP_OK &&
        book_cover_thumbnail(data,size,png,pixels);
    free(data);
    return ok;
}

static void save_book_preview(const char *owner, const wr_book_t *book, const char *epub) {
    char path[WR_PATH], temp[WR_PATH+8];
    if (!cover_path(owner, book, path)) return;
    struct stat st;
    const size_t bytes = BOOK_COVER_W * BOOK_COVER_H;
    if (!stat(path, &st) && st.st_size == bytes) return;
    uint8_t *pixels = json_alloc(bytes);
    if (!pixels) return;
    if (preview_from_epub(epub, pixels)) {
        snprintf(temp, sizeof(temp), "%s.part", path);
        if (write_file(temp, pixels, bytes)) {
            if (!stat(path, &st) && st.st_size != bytes) unlink(path);
            if (rename(temp, path)) unlink(temp);
        }
    }
    free(pixels);
}

// Queue only visible, already cached books. Missing thumbnails never trigger HTTP.
typedef struct { char owner[WR_ID], id[WR_ID]; } wr_preview_t;
static EXT_RAM_BSS_ATTR wr_preview_t s_previews[9];
static unsigned s_preview_count;

void wr_preview_request(const wr_book_t *book) {
    wr_preview_t next = {0};
    if (!s_worker || !book || !wr_safe(book->id)) return;
    wr_account(next.owner, NULL, NULL);
    snprintf(next.id, sizeof(next.id), "%s", book->id);
    portENTER_CRITICAL(&s_lock);
    unsigned i = 0;
    while (i < s_preview_count && memcmp(&next, &s_previews[i], sizeof(next))) ++i;
    if (i == s_preview_count && i < sizeof(s_previews)/sizeof(*s_previews)) s_previews[s_preview_count++] = next;
    portEXIT_CRITICAL(&s_lock);
    xTaskNotifyGive(s_worker);
}

static void rebuild_preview(const wr_preview_t *item) {
    char epub[WR_PATH];
    wr_book_t book = {0};
    memcpy(book.id, item->id, sizeof(book.id));
    WR_SD_SCOPE(WR_DIR);
    if (scope.allowed && owned_path(item->owner, item->id, epub))
        save_book_preview(item->owner, &book, epub);
}

static bool sync_shelf(void) {
    wr_shelf_header_t header = {0};
    snprintf(header.owner, sizeof(header.owner), "%s", s_http_account.owner);
    wr_book_t *records = NULL;
    bool ok = false;
    for (unsigned attempt = 0; attempt < 3 && !wr_cancelled(); ++attempt) {
        http_keepalive_drop();
        wr_shelf_stream_t *parser = wr_shelf_stream_new();
        if (!parser) { wr_error_set("书架内存不足"); return false; }
        bool received = false;
        http_request("/web/shelf/sync", NULL, NULL, 16u * 1024u * 1024u, NULL,
                     wr_shelf_chunk, parser, &received, NULL);
        bool expired = s_expired;
        ok = wr_shelf_finish(parser, received, &expired, &records, &header.count);
        if (ok) break;
        if (expired) {
            s_expired = true;
            if (!attempt && renew_session()) continue;
            break;
        }
        if (received || wr_cancelled() || attempt == 2) break;
        vTaskDelay(pdMS_TO_TICKS(800u * (attempt + 1)));
    }
    if (!ok) return false;
    WR_SD_SCOPE(WR_DIR);
    if (!scope.allowed || !ensure_directory(WR_DIR)) {
        free(records);
        wr_error_set("SD 卡不可用，无法保存书架");
        return false;
    }
    // Keep wire order in storage. Sorting/filtering operates on UI index keys only.
    wr_work_progress(header.count, header.count);
    ok = !wr_cancelled();
    if (ok) {
        FILE *file = fopen(WR_INDEX_TEMP, "wb");
        ok = file && fwrite(&header, sizeof(header), 1, file) == 1;
        for (unsigned i = 0; ok && i < header.count; ++i) ok = fwrite(&records[i], sizeof(*records), 1, file) == 1;
        if (file) {
            if (fflush(file) || fsync(fileno(file))) ok = false;
            if (fclose(file)) ok = false;
        }
        if (ok && !wr_cancelled()) {
            // FAT rename cannot replace an existing destination.
            const char *backup = WR_DIR "/shelf.prev";
            if (!access(WR_INDEX, F_OK))
                ok = (!unlink(backup) || errno == ENOENT) && !rename(WR_INDEX, backup);
            else ok = errno == ENOENT;
            if (ok) ok = !rename(WR_INDEX_TEMP, WR_INDEX);
            if (ok) unlink(backup); // open_shelf falls back to .prev if publication failed.
        } else ok = false;
        if (!ok) unlink(WR_INDEX_TEMP);
    }
    if (ok && index_lock()) {
        shelf_mem_clear_locked();
        s_shelf_mem = records;
        s_shelf_mem_count = header.count;
        snprintf(s_shelf_mem_owner, sizeof(s_shelf_mem_owner), "%s", header.owner);
        index_unlock();
        records = NULL;
    }
    free(records);
    if (!ok && !wr_cancelled()) s_error_message = "书架索引写入 SD 卡失败";
    return ok;
}

static bool check_session(void) {
    int64_t started = esp_timer_get_time();
    char path[192];
    int path_size = snprintf(path, sizeof(path), "/web/shelf/sync?onlyBookid=1&cbcount=1&userVid=%s",
                             s_http_account.owner);
    if (path_size < 0 || (size_t)path_size >= sizeof(path) || !wr_safe(s_http_account.owner)) {
        s_error_message = "无法验证微信读书登录状态，请稍后重试";
        return false;
    }
    cJSON *response = wr_json(path, NULL);
    if (!response) return false;
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(response, "data");
    if (!cJSON_IsObject(payload)) payload = response;
    const char *const index_keys[] = {"bookIds", "bookids", "books", "updated"};
    bool valid = false;
    for (size_t i = 0; i < sizeof(index_keys) / sizeof(index_keys[0]); ++i) {
        const cJSON *index = cJSON_GetObjectItemCaseSensitive(payload, index_keys[i]);
        if (cJSON_IsArray(index) || cJSON_IsObject(index)) { valid = true; break; }
    }
    cJSON_Delete(response);
    if (valid) {
        ESP_LOGI("WEREAD", "session check mode=light elapsed_ms=%lld", (long long)((esp_timer_get_time()-started)/1000));
        return true;
    }
    if (s_expired) return false;
    wr_error_set("暂时无法确认登录状态");
    return valid;
}

static bool login(void) {
    s_http_account.token[0] = 0;
    /* Start a new QR login without replaying a stale account's refresh cookie. */
    if (!clear_session_cookies()) {
        s_error_message = "无法清理旧登录态，请重试";
        return false;
    }
    cJSON *json = wr_json("/api/auth/getLoginUid", NULL);
    if (!json) return false;
    char uid[128], path[220];
    const cJSON *uid_field = cJSON_GetObjectItemCaseSensitive(json,"uid");
    if (!uid_field) uid_field = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(json,"data"),"uid");
    bool ok = wr_value(uid_field, uid, sizeof(uid)) && wr_safe(uid);
    cJSON_Delete(json);
    if (!ok) return false;
    portENTER_CRITICAL(&s_lock);
    snprintf(s_qr, sizeof(s_qr), WR_HOST "/web/confirm?uid=%s", uid);
    portEXIT_CRITICAL(&s_lock);
    snprintf(path, sizeof(path), "/api/auth/getLoginInfo?uid=%s&otp=", uid);
    for (int i = 0; i < 120 && !wr_cancelled(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        json = wr_json(path, NULL);
        if (!json) {
            if (s_expired) return false;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        const cJSON *data = cJSON_GetObjectItemCaseSensitive(json, "data");
        if (!cJSON_IsObject(data)) data = json;
        const cJSON *success = cJSON_GetObjectItemCaseSensitive(data, "succeed");
        if (!success) success = cJSON_GetObjectItemCaseSensitive(json, "succeed");
        if (cJSON_IsTrue(success) || (cJSON_IsNumber(success) && success->valueint == 1) ||
            (cJSON_IsString(success) && (!strcmp(success->valuestring,"1") || !strcmp(success->valuestring,"true")))) {
            wr_account_t account = {0};
            const cJSON *vid = cJSON_GetObjectItemCaseSensitive(data, "webLoginVid");
            if (!vid) vid = cJSON_GetObjectItemCaseSensitive(data, "vid");
            if (!vid) vid = cJSON_GetObjectItemCaseSensitive(data, "userVid");
            if (!vid) vid = cJSON_GetObjectItemCaseSensitive(data, "user_vid");
            ok = wr_value(vid, account.owner, sizeof(account.owner)) && wr_safe(account.owner) &&
                wr_value(cJSON_GetObjectItemCaseSensitive(data, "accessToken"), account.token, sizeof(account.token)) &&
                wr_safe(account.token) && !wr_cancelled();
            account.library = strcmp(account.owner,s_http_account.owner) ? esp_random() : s_http_account.library;
            if (ok) ok = save_account(&account);
            cJSON_Delete(json);
            if (!ok) return false;
            if (strcmp(account.owner, s_http_account.owner)) {
                WR_SD_SCOPE(WR_DIR);
                if (scope.allowed) {
                    // 只清「微信读书书架」的索引；旧书转普通本地书，正文与封面都留下。
                    // Drop only the WeRead shelf index: the books become plain local books,
                    // so the EPUB and its cached cover stay on the card.
                    unlink(WR_INDEX);
                    unlink(WR_DIR "/shelf.prev");
                    unlink(WR_CACHED);
                    unlink(WR_CACHED_PREV);
                    unlink(WR_CACHED_PART);
                }
                indexes_mem_clear();
                // 换账号：旧会话立即失效，避免把旧账号的时长记到新账号。
                // Account switched: retire the old session so its time can never bill the new one.
                radio_hold(false);
                memset(&s_reading, 0, sizeof(s_reading));
            }
            s_http_account = account;
            return true;
        }
        cJSON_Delete(json);
    }
    return false;
}

bool wr_logout(bool remove_books) {
    if (wr_status(NULL, 0, NULL, NULL) == WR_BUSY) return false;
    wr_account_t account;
    if (!read_account(&account)) return true;
    if (remove_books) {
        WR_SD_SCOPE(WR_DIR);
        if (!scope.allowed || !wr_safe(account.owner)) return false;
        char path[WR_PATH];
        size_t width;
        FILE *files = open_cached(account.owner,"rb", &width);
        if (!files && errno != ENOENT) return false;
        bool ok = true;
        wr_book_t item;
        while (files && wr_record_read(files, width, &item)) {
            if (!owned_path(account.owner,item.id,path) || (unlink(path) && errno != ENOENT)) { ok = false; break; }
            (void)book_progress_forget(path);
            (void)book_title_clear(path);
        }
        if (files) { ok = ok && !ferror(files); fclose(files); }
        if (!ok) return false;
        remove_previews(account.owner);
        if (unlink(WR_INDEX) && errno != ENOENT) return false;
        if (unlink(WR_DIR "/shelf.prev") && errno != ENOENT) return false;
        if (unlink(WR_CACHED) && errno != ENOENT) return false;
        if (unlink(WR_CACHED_PREV) && errno != ENOENT) return false;
        if (unlink(WR_CACHED_PART) && errno != ENOENT) return false;
    }
    indexes_mem_clear();
    memset(account.token, 0, sizeof(account.token));
    if (!save_account(&account)) return false;
    return clear_session_cookies();
}

static void run_work(const wr_work_t *work) {
    char path[WR_PATH];
    const int64_t work_started_us = esp_timer_get_time();
    bool ok = false;
    const bool cache_radio_boost = work->kind == WR_CACHE && wr_online();
    if (cache_radio_boost) {
        radio_hold(true);
        ESP_LOGI("WEREAD", "cache radio performance mode enabled");
    }
    if (work->kind == WR_LOGIN) s_report_fields.expires = 0;
    ESP_LOGI("WEREAD", "work start kind=%d internal_free=%u largest=%u", work->kind,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    s_expired = false;
    s_error_message = "操作失败，请检查网络后重试";
    read_account(&s_http_account);
    s_cookies[0] = 0;
    restore_session_cookie();
    if (!s_cookies[0] && s_http_account.token[0])
        snprintf(s_cookies,sizeof(s_cookies),"wr_vid=%s; wr_skey=%s",s_http_account.owner,s_http_account.token);
    ESP_LOGI("WEREAD", "session cookies restored vid=%d skey=%d refresh=%d",
             session_cookie_has("wr_vid"), session_cookie_has("wr_skey"), session_cookie_has("wr_rt"));
    if (time(NULL) < 1704067200 && wr_online()) {
        uint32_t utc;
        (void)read_pico_transfer_sync_time_online(&utc);
    }
    if (work->kind == WR_LOGIN) ok = login();
    else if (s_http_account.token[0] && !wr_cancelled()) {
        switch (work->kind) {
        case WR_CHECK: ok = check_session(); break;
        case WR_SYNC: ok = sync_shelf(); break;
        case WR_CACHE: {
            WR_SD_SCOPE(WR_DIR);
            if (!scope.allowed) { s_error_message="缓存失败：SD 卡当前不可用"; ok=false; }
            else if (!ensure_directory(WR_DIR)) { s_error_message="缓存失败：无法创建缓存目录"; ok=false; }
            else if (!owned_path(s_http_account.owner,work->book.id,path)) { s_error_message="缓存失败：书籍标识无效"; ok=false; }
            else if (!ensure_directory(app_settings_books_dir())) { s_error_message="缓存失败：无法创建书籍保存目录"; ok=false; }
            else ok=wr_cache(&work->book,path,s_http_account.library);
            if (!ok) ESP_LOGE("WEREAD","cache failed book=%s phase=download-or-package error=%s errno=%d",work->book.id,s_error_message,errno);
            if (ok) {
                save_book_preview(s_http_account.owner, &work->book, path);
                ok = remember_cached(&work->book);
                if (ok && work->book.title[0]) (void)book_title_set(path,work->book.title);
                if (!ok) s_error_message="缓存失败：书籍已下载，但本地缓存索引写入失败";
            }
            break;
        }
        case WR_UPLOAD: case WR_DOWNLOAD: {
            const char *why = NULL;
            if (!wr_book_path(&work->book, path)) {
                s_error_message = "这本书还没有缓存，无法同步进度";
                break;
            }
            ok = wr_progress(&work->book, path, work->kind == WR_UPLOAD, &why);
            // 需求要求区分「没有本地进度」「无法定位章节」，不再统一报网络错误。
            if (!ok && why) s_error_message = why;
            break;
        }
        default: break;
        }
    } else if (!wr_cancelled()) {
        s_error_message = "登录已失效，请重新扫码";
        s_expired = true;
    }
    if (cache_radio_boost) {
        radio_hold(false);
        ESP_LOGI("WEREAD", "cache radio performance mode restored");
    }
    if (s_expired && s_http_account.token[0]) {
        memset(s_http_account.token, 0, sizeof(s_http_account.token));
        (void)save_account(&s_http_account);
    }
    memset(&s_http_account, 0, sizeof(s_http_account));
    memset(s_cookies, 0, sizeof(s_cookies));
    ESP_LOGI("WEREAD","work done kind=%d ok=%d canceled=%d elapsed_ms=%lld stack_hwm=%u internal_free=%u psram_free=%u",
             work->kind,ok,wr_cancelled(),(long long)((esp_timer_get_time()-work_started_us)/1000),
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    portENTER_CRITICAL(&s_lock);
    s_qr[0] = 0;
    s_result_message = s_error_message;
    s_result = s_expired ? WR_EXPIRED : s_changed ? WR_CHANGED :
        (ok && work->kind == WR_CACHE) ? WR_OK : s_paused ? WR_PAUSED :
        wr_cancelled() ? WR_CANCELLED : ok ? WR_OK : WR_FAILED;
    portEXIT_CRITICAL(&s_lock);
}

void wr_work_progress(unsigned done, unsigned total) {
    portENTER_CRITICAL(&s_lock);
    s_done = done;
    s_total = total;
    portEXIT_CRITICAL(&s_lock);
}

bool wr_start(wr_job_t job, const wr_book_t *book, unsigned first, unsigned count) {
    portENTER_CRITICAL(&s_lock);
    bool accepted = s_worker && s_result != WR_BUSY;
    if (accepted) {
        s_work.kind = job;
        s_work.first = first;
        s_work.count = count;
        if (book) s_work.book = *book;
        else memset(&s_work.book, 0, sizeof(s_work.book));
        s_work_pending = true;
        s_paused = s_changed = false;
        atomic_store(&s_cancel, false);
        s_result = WR_BUSY;
        s_active_job = job;
        s_done = s_total = 0;
        s_qr[0] = 0;
    } else if (!s_worker) {
        s_result_message = "微信读书后台未初始化，请重启设备";
    }
    portEXIT_CRITICAL(&s_lock);
    if (accepted) xTaskNotifyGive(s_worker);
    return accepted;
}

wr_result_t wr_status(char *qr, size_t qr_size, unsigned *done, unsigned *total) {
    portENTER_CRITICAL(&s_lock);
    wr_result_t result = s_result;
    if (qr && qr_size) {
        size_t n = strnlen(s_qr, qr_size-1);
        memcpy(qr, s_qr, n);
        qr[n] = 0;
    }
    if (done) *done = s_done;
    if (total) *total = s_total;
    portEXIT_CRITICAL(&s_lock);
    return result;
}

bool wr_busy(void) { return wr_status(NULL, 0, NULL, NULL) == WR_BUSY; }

bool wr_reporting_book(const char *path, wr_book_t *book) {
    char expected[WR_PATH], prefix[16];
    wr_account_t account;
    if (!read_account(&account) || !account.token[0]) return false;
    const char *base = strrchr(path, '/');
    if (!base) return false;
    snprintf(prefix, sizeof(prefix), "/wr-%08lx+", (unsigned long)account.library);
    if (strncmp(base, prefix, strlen(prefix))) return false;
    const char *id = base + strlen(prefix), *ext = strrchr(id, '.');
    if (!ext || strcmp(ext, ".epub") || ext == id || (size_t)(ext-id) >= WR_ID) return false;
    memset(book, 0, sizeof(*book));
    memcpy(book->id, id, ext-id);
    return owned_path(account.owner, book->id, expected) && !strcmp(expected, path) && cached_record(account.owner,book->id);
}

typedef enum { REPORT_RETRY, REPORT_CONFIRMED, REPORT_UNKNOWN, REPORT_ACCOUNT_CHANGED } report_result_t;

static bool same_report_book(const wr_report_t *a, const wr_report_t *b) {
    return a->library == b->library && !strcmp(a->owner, b->owner) && !strcmp(a->book_id, b->book_id);
}

static report_result_t run_report(const wr_report_t *job, const char **stage) {
    *stage = "account";
    if (!account_is(job->owner, job->library)) return REPORT_ACCOUNT_CHANGED;
    *stage = "wifi";
    if (!wr_online()) return REPORT_RETRY;
    wr_chapter_t chapter;
    unsigned offset, pct;
    *stage = "get_progress";
    if (!wr_remote_position(job->book_id, &chapter, &offset, &pct)) return REPORT_RETRY;

    bool cached = s_report_fields.expires > esp_timer_get_time() &&
        same_report_book(job, &s_report_fields.account_book) && !strcmp(chapter.id, s_report_fields.chapter);
    ESP_LOGI("WEREAD", "report reader fields cache_hit=%d seconds=%u", cached, job->seconds);
    if (!cached) {
        *stage = "reader_fields";
        if (report_display_busy()) return REPORT_RETRY;
        s_report_fields.expires = 0;
        if (!wr_reader(job->book_id, chapter.id, &s_report_fields.fields)) return REPORT_RETRY;
        s_report_fields.account_book = *job;
        memcpy(s_report_fields.chapter, chapter.id, sizeof(chapter.id));
        s_report_fields.expires = esp_timer_get_time() + 300000000;
    }

    *stage = "check_progress";
    wr_chapter_t current;
    unsigned current_offset, current_pct;
    if (!wr_remote_position(job->book_id, &current, &current_offset, &current_pct) ||
        strcmp(current.id, chapter.id) || current_offset != offset || current_pct != pct)
        return REPORT_RETRY;
    if (!account_is(job->owner, job->library)) return REPORT_ACCOUNT_CHANGED;
    *stage = "submit";
    if (report_display_busy()) return REPORT_RETRY;
    bool post_started = false;
    if (!wr_send_duration(job->book_id, &chapter, offset, pct, job->seconds,
                          &s_report_fields.fields, &post_started)) {
        if (post_started) s_report_fields.expires = 0;
        return post_started ? REPORT_UNKNOWN : REPORT_RETRY;
    }
    if (account_is(job->owner, job->library) && !add_stats(job->owner, job->seconds))
        ESP_LOGW("WEREAD", "report confirmed but local stats write failed seconds=%u", job->seconds);
    return REPORT_CONFIRMED;
}

static void process_report(unsigned slot, const wr_report_t *job) {
    const char *stage;
    s_processing_report = true;
    report_result_t result = run_report(job, &stage);
    s_processing_report = false;
    memset(s_cookies, 0, sizeof(s_cookies));
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    wr_report_t *pending = &s_reports[slot];
    if (result == REPORT_RETRY) {
        if (pending->failures < 5) ++pending->failures;
        pending->retry_at = now + (2000000LL << pending->failures);
    } else {
        pending->seconds -= job->seconds;
        pending->retry_at = 0;
        pending->failures = 0;
        if (result == REPORT_ACCOUNT_CHANGED) pending->seconds = 0;
    }
    unsigned remaining = pending->seconds;
    portEXIT_CRITICAL(&s_lock);
    const char *outcome = result == REPORT_CONFIRMED ? "confirmed" :
        result == REPORT_RETRY ? "retry" : result == REPORT_UNKNOWN ? "unknown" : "account_changed";
    ESP_LOGI("WEREAD", "report result=%s stage=%s seconds=%u pending=%u",
             outcome, stage, job->seconds, remaining);
}

static void worker_task(void *arg) {
    (void)arg;
    for (;;) {
        int64_t now = esp_timer_get_time();
        int slot = -1;
        bool pending = false;
        wr_report_t report;
        portENTER_CRITICAL(&s_lock);
        wr_preview_t preview = {0};
        bool work = s_work_pending;
        if (work) s_work_pending = false;
        if (!work) {
            bool reader_idle = !s_reader_scanning && (!s_reader_scan_end || now - s_reader_scan_end >= 1200000);
            for (unsigned i = 0; i < sizeof(s_reports)/sizeof(s_reports[0]); ++i) {
                if (!s_reports[i].seconds) continue;
                pending = true;
                if (reader_idle && s_reports[i].retry_at <= now &&
                    (slot < 0 || s_reports[i].retry_at < report.retry_at)) {
                    slot = (int)i;
                    report = s_reports[i];
                }
            }
        }
        if (!work && slot < 0 && s_preview_count) preview = s_previews[--s_preview_count];
        portEXIT_CRITICAL(&s_lock);

        if (work) {
            // 发布完成前，WR_BUSY 保证任务参数不能被覆盖。/ WR_BUSY protects the job until its result is published.
            run_work(&s_work);
            http_keepalive_drop();
        } else if (slot >= 0) {
            process_report((unsigned)slot, &report);
            http_keepalive_drop();
        } else {
            if (preview.id[0]) { rebuild_preview(&preview); continue; }
            ulTaskNotifyTake(pdTRUE, pending ? pdMS_TO_TICKS(500) : portMAX_DELAY);
        }
    }
}

void wr_init(void) {
    if (s_worker) return;
    if (!s_index_mutex) s_index_mutex = xSemaphoreCreateMutexStatic(&s_index_mutex_storage);
    if (!s_cookie_mutex) s_cookie_mutex = xSemaphoreCreateMutexStatic(&s_cookie_mutex_storage);
    if (!s_cookie_mutex) {
        ESP_LOGE("WEREAD", "cookie mutex initialization failed");
        return;
    }
    s_worker = xTaskCreateStatic(worker_task, "weread", sizeof(s_worker_stack),
                                 NULL, 2, s_worker_stack, &s_worker_tcb);
    if (s_worker) {
        ESP_LOGI("WEREAD", "worker ready stack=%u reset_reason=%d",
                 (unsigned)sizeof(s_worker_stack), (int)esp_reset_reason());
    } else ESP_LOGE("WEREAD", "worker initialization failed");
}

void wr_reading_start(const char *path, bool enabled, int64_t now_ms) {
    wr_reading_stop(true);
    if (!enabled || !wr_reporting_book(path, &s_reading.book)) return;
    wr_account_t account;
    if (!read_account(&account) || !account.token[0]) { memset(&s_reading, 0, sizeof(s_reading)); return; }
    snprintf(s_reading.owner, sizeof(s_reading.owner), "%s", account.owner);
    s_reading.library = account.library;
    s_reading.attached = true;
    s_reading.last = now_ms;
    // 需求：这次阅读的上报期间保持 Wi-Fi 启用。
    radio_hold(true);
}

static void report_reading(void) {
    const unsigned seconds = s_reading.ms / 1000;
    if (!seconds || !s_reading.owner[0] || !s_worker) return;
    wr_report_t job = { .library = s_reading.library, .seconds = seconds };
    memcpy(job.book_id, s_reading.book.id, sizeof(job.book_id));
    memcpy(job.owner, s_reading.owner, sizeof(job.owner));
    portENTER_CRITICAL(&s_lock);
    wr_report_t *empty = NULL, *entry = NULL;
    for (unsigned i = 0; i < sizeof(s_reports)/sizeof(s_reports[0]); ++i) {
        if (!s_reports[i].seconds) {
            if (!empty) empty = &s_reports[i];
        } else if (same_report_book(&job, &s_reports[i])) {
            entry = &s_reports[i];
            break;
        }
    }
    bool accepted = false;
    if (entry && seconds <= UINT32_MAX - entry->seconds) {
        entry->seconds += seconds;
        accepted = true;
    } else if (!entry && empty) {
        *empty = job;
        accepted = true;
    }
    portEXIT_CRITICAL(&s_lock);
    if (!accepted) return;
    s_reading.ms %= 1000;
    xTaskNotifyGive(s_worker);
}

void wr_reading_tick(bool active, int64_t now_ms) {
    if (!s_reading.attached) return;
    if (!s_reading.last) { s_reading.last = now_ms; return; }
    int64_t elapsed = now_ms - s_reading.last;
    s_reading.last = now_ms;
    // 断网只停发送不停计时：连接恢复后把这段一起补上（需求 4「暂停发送，恢复后继续」）。
    if (active && elapsed > 0 && elapsed <= 5000) s_reading.ms += (unsigned)elapsed;
    if (!active) radio_hold(false);
    else if (wr_online()) radio_hold(true);
    if (s_reading.ms >= 60000) report_reading();
}

void wr_reading_stop(bool close) {
    if (s_reading.attached) report_reading();
    if (close && s_reading.ms >= 1000)
        ESP_LOGW("WEREAD", "report queue unavailable at close seconds=%u", s_reading.ms / 1000);
    radio_hold(false);
    s_reading.last = 0;
    if (close) memset(&s_reading, 0, sizeof(s_reading));
}
