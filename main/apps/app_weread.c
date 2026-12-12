#include "app_weread.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "app_content_open.h"
#include "app_transfer_mode.h"
#include "book_cover.h"
#include "book_progress.h"
#include "book_store.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "read_pico_search.h"
#include "settings.h"
#include "ui_gesture.h"
#include "ui_keyboard.h"
#include "ui_kit.h"
#include "ui_nav.h"
#include "ui_root_style.h"
#include "ui_text_edit.h"
#include "ui_text_input.h"
#include "ui_wifi_qr.h"
#include "weread.h"

extern const app_desc_t app_book, app_transfer;

typedef enum { SHELF, ACCOUNT, ACTIONS, LOGOUT, ASK_WIFI, CONNECTING, WORK, DISCARD, SEARCH } wr_view_t;
enum { WR_CAT_ALL = 0, WR_CAT_CACHED = 1, WR_CAT_UNCACHED = 2, WR_CAT_COUNT = 3 };
enum { WR_ORDER_TITLE = 0, WR_ORDER_RECENT = 1, WR_ORDER_PROGRESS = 3 };
enum { WR_MENU_NONE = 0, WR_MENU_CATEGORY = 1, WR_MENU_SORT = 2, WR_MENU_ACCOUNT = 3 };
/* 书架槽位由样式决定：网格 9、列表 8。数组按上限开，用前先夹紧，改样式不会越界。 */
#define WR_SLOTS 9
static wr_view_t s_view;
static wr_job_t s_job, s_after_wifi;
static bool s_wait_wifi, s_wifi_open, s_from_home, s_back_to_weread, s_return_once;
static bool s_check_pending, s_silent_check;
static int64_t s_session_verified_us, s_check_fail_until_us;
static int s_page, s_total_count, s_visible_count;
static int *s_visible_index;
static int s_visible_capacity;
static unsigned s_selected_index;
static wr_book_t s_books[WR_SLOTS], s_selected;
static bool s_cached[WR_SLOTS], s_selected_cached, s_logged;
static int s_pressed = -1;          /* 0 排序 / 1 账户信息：右上控件按下反馈 */
static int64_t s_pressed_until;
static int s_pending_action = -1;   /* 按下反馈画完后要执行的动作 */
static wr_job_t s_retry_job;        /* 失败后允许一键重试的动作 */
static bool s_has_retry;
static char s_open[WR_PATH], s_offline[WR_PATH], s_qr[180];
static const char *s_message;
static uint8_t *s_cover_pixels;
static unsigned s_done, s_total;
static int64_t s_progress_ms;
static bool s_reconnecting, s_cancel_requested, s_restart_changed;
static unsigned s_resume_done[WR_SLOTS], s_resume_total[WR_SLOTS];
static unsigned s_resume_chapter, s_resume_count;
static int s_category = WR_CAT_ALL;
static int s_order_mode = WR_ORDER_RECENT;
static bool s_order_desc = true;
static int s_open_menu = WR_MENU_NONE;
static char s_query[65], s_search_draft[65];
static ui_text_edit_t s_search_input;
static bool s_visible_dirty = true;

#define WR_SESSION_VERIFY_TTL_US (30LL * 60LL * 1000LL * 1000LL)
#define WR_CHECK_FAIL_BACKOFF_US (60LL * 1000LL * 1000LL)

static void mark_visible_dirty(void) { s_visible_dirty = true; }

static const char *const s_category_labels[WR_CAT_COUNT] = {"未分类", "已缓存", "未缓存"};

static bool session_verified_recently(void) {
    int64_t verified = s_session_verified_us;
    return verified > 0 && esp_timer_get_time() - verified < WR_SESSION_VERIFY_TTL_US;
}

static void session_verification_result(wr_result_t status) {
    if (status == WR_OK) s_session_verified_us = esp_timer_get_time();
    else if (status == WR_EXPIRED) s_session_verified_us = 0;
}

static void close_menus(void) { s_open_menu = WR_MENU_NONE; }

static const char *category_title(void) {
    return s_category == WR_CAT_ALL ? "书架" : s_category_labels[s_category];
}

static const char *order_label(void) {
    if (s_order_mode == WR_ORDER_TITLE) return "书名排序";
    if (s_order_mode == WR_ORDER_PROGRESS) return "阅读进度";
    return "最近阅读";
}

static int pages(void) {
    int slots = app_book_shelf_slots();
    return s_visible_count ? (s_visible_count + slots - 1) / slots : 1;
}

static bool book_is_cached(const wr_book_t *book) {
    char path[WR_PATH];
    return wr_book_path(book, path);
}

static uint8_t book_progress_pct(const wr_book_t *book) {
    char path[WR_PATH];
    struct stat st;
    book_progress_t progress;
    if (!wr_book_path(book, path) || stat(path, &st) != 0 || st.st_size <= 0) return 0;
    if ((uint64_t)st.st_size > UINT32_MAX) return 0;
    if (!book_progress_load(path, (uint32_t)st.st_size, &progress)) return 0;
    return progress.pct;
}

typedef struct {
    char title[160], author[96];
} sort_key_t;
static sort_key_t *s_sort_keys;
static uint32_t *s_sort_values;

static int cmp_visible(const void *left, const void *right) {
    int ia = *(const int *)left, ib = *(const int *)right;
    int cmp = 0;
    if (s_order_mode == WR_ORDER_TITLE) {
        const sort_key_t *a = &s_sort_keys[ia], *b = &s_sort_keys[ib];
        cmp = strcasecmp(a->title,b->title);
        if (!cmp) cmp = strcasecmp(a->author,b->author);
    } else cmp = (s_sort_values[ia] > s_sort_values[ib]) - (s_sort_values[ia] < s_sort_values[ib]);
    if (!cmp) return ia - ib;
    return s_order_desc ? -cmp : cmp;
}

static bool ensure_visible_capacity(int need) {
    if (need <= s_visible_capacity) return true;
    int cap = s_visible_capacity ? s_visible_capacity : 32;
    while (cap < need) cap *= 2;
    int *next = heap_caps_realloc(s_visible_index, (size_t)cap * sizeof(*next),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!next) next = realloc(s_visible_index, (size_t)cap * sizeof(*next));
    if (!next) return false;
    s_visible_index = next;
    s_visible_capacity = cap;
    return true;
}

static void rebuild_visible(void) {
    s_logged = wr_account(NULL, NULL, NULL);
    s_total_count = wr_shelf_count();
    s_visible_count = 0;
    if (!ensure_visible_capacity(s_total_count > 0 ? s_total_count : 1)) {
        s_visible_count = 0;
        s_visible_dirty = false;
        return;
    }
    if (s_total_count > 1) {
        unsigned caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        if (s_order_mode == WR_ORDER_TITLE)
            s_sort_keys = heap_caps_malloc(s_total_count * sizeof(*s_sort_keys), caps);
        else s_sort_values = heap_caps_malloc(s_total_count * sizeof(*s_sort_values), caps);
    }
    for (int i = 0; i < s_total_count; ++i) {
        wr_book_t book;
        if (!wr_shelf_get(i, &book) || !book.id[0]) continue;
        if (s_category != WR_CAT_ALL && book_is_cached(&book) != (s_category == WR_CAT_CACHED)) continue;
        if (s_query[0] &&
            !read_pico_search_match(book.title, s_query) &&
            !read_pico_search_match(book.author, s_query)) continue;
        if (s_sort_keys) {
            memcpy(s_sort_keys[i].title, book.title, sizeof(book.title));
            memcpy(s_sort_keys[i].author, book.author, sizeof(book.author));
        } else if (s_sort_values) {
            s_sort_values[i] = s_order_mode == WR_ORDER_PROGRESS ? book_progress_pct(&book) : book.updated;
        }
        s_visible_index[s_visible_count++] = i;
    }
    if (s_sort_keys || s_sort_values) {
        qsort(s_visible_index, s_visible_count, sizeof(*s_visible_index), cmp_visible);
        free(s_sort_values);
        s_sort_values = NULL;
        free(s_sort_keys);
        s_sort_keys = NULL;
    }
    if (s_page >= pages()) s_page = pages() - 1;
    if (s_page < 0) s_page = 0;
    s_visible_dirty = false;
}

static void refresh_shelf(void) {
    if (s_visible_dirty) rebuild_visible();
    else s_logged = wr_account(NULL, NULL, NULL);
    int slots = app_book_shelf_slots();
    if (slots > WR_SLOTS) slots = WR_SLOTS;
    for (int i = 0; i < slots; ++i) {
        char path[WR_PATH];
        memset(&s_books[i], 0, sizeof(s_books[i]));
        s_cached[i] = false;
        s_resume_done[i] = s_resume_total[i] = 0;
        int vis = s_page * slots + i;
        if (vis < 0 || vis >= s_visible_count) continue;
        int idx = s_visible_index[vis];
        if (!wr_shelf_get(idx, &s_books[i])) {
            memset(&s_books[i], 0, sizeof(s_books[i]));
            continue;
        }
        s_cached[i] = wr_book_path(&s_books[i], path);
        if (!s_cached[i] && s_logged)
            (void)wr_cache_resume_info(&s_books[i], &s_resume_done[i], &s_resume_total[i]);
    }
}

static void connect_wifi(app_ctx_t *ctx) {
    s_message = NULL;
    s_has_retry = false;
    wr_network_t net = wr_network_ensure();
    if (net == WR_NET_CONNECTING || net == WR_NET_RECONNECTING || net == WR_NET_ONLINE) {
        s_view = CONNECTING;
        return;
    }
    if (net == WR_NET_IN_USE) {
        s_view = s_wifi_open ? ASK_WIFI : SHELF;
        s_wifi_open = s_wait_wifi = false;
        s_message = "请先结束文件传输、热点或 USB 存储";
        return;
    }
    app_transfer_request_wifi_then_return();
    ctx->request_app = &app_transfer;
}

static void open_book(app_ctx_t *ctx, bool offline) {
    if (offline) snprintf(s_offline, sizeof(s_offline), "%s", s_open);
    if (s_from_home ? app_book_request_open_from_home(s_open) : app_book_request_open(s_open)) {
        s_return_once = s_back_to_weread;
        ctx->request_app = &app_book;
    }
    s_open[0] = 0;
    s_view = SHELF;
}

bool app_weread_take_offline(const char *path) {
    if (!s_offline[0] || strcmp(s_offline, path)) return false;
    s_offline[0] = 0;
    return true;
}

bool app_weread_take_return(void) {
    bool back = s_return_once;
    s_return_once = false;
    return back;
}

bool app_weread_confirm_open(app_ctx_t *ctx, const char *path, bool from_home) {
    wr_book_t book;
    if (wr_online() || !wr_reporting_book(path, &book)) return false;
    snprintf(s_open, sizeof(s_open), "%s", path);
    s_from_home = from_home;
    s_back_to_weread = false;
    s_view = ASK_WIFI;
    ctx->request_app = &app_weread;
    return true;
}

static app_redraw_t start(app_ctx_t *ctx, wr_job_t job) {
    if (wr_status(NULL, 0, NULL, NULL) == WR_BUSY) {
        s_message = "请等待当前操作完成";
        return APP_REDRAW_PAGE;
    }
    if (!wr_online() || wr_network_ensure() != WR_NET_ONLINE) {
        s_wait_wifi = true;
        s_after_wifi = job;
        connect_wifi(ctx);
        return APP_REDRAW_PAGE;
    }
    s_message = NULL;
    s_has_retry = false;
    s_silent_check = false;
    s_reconnecting = s_cancel_requested = s_restart_changed = false;
    s_job = job;
    s_done = s_total = 0;
    s_qr[0] = 0;
    s_view = WORK;
    close_menus();
    bool accepted = job == WR_CACHE ? wr_cache_resume(&s_selected) :
        wr_start(job, &s_selected, s_selected_index, 0);
    if (!accepted) {
        s_view = job == WR_LOGIN ? ACCOUNT : SHELF;
        s_message = wr_result_message();
    }
    return APP_REDRAW_PAGE;
}

static void request_silent_check(void) {
    if (!s_logged || session_verified_recently()) return;
    if (esp_timer_get_time() < s_check_fail_until_us) return;
    s_check_pending = true;
    if (!wr_online() || wr_status(NULL, 0, NULL, NULL) == WR_BUSY) return;
    s_check_pending = false;
    s_silent_check = true;
    s_job = WR_CHECK;
    s_done = s_total = 0;
    if (!wr_start(WR_CHECK, NULL, 0, 0)) {
        s_silent_check = false;
        s_check_fail_until_us = esp_timer_get_time() + WR_CHECK_FAIL_BACKOFF_US;
    }
}

static void enter(app_ctx_t *ctx) {
    refresh_shelf();
    if (!s_cover_pixels) s_cover_pixels = heap_caps_malloc(BOOK_COVER_W * BOOK_COVER_H, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_wifi_open) {
        if (wr_online()) { s_wifi_open = false; open_book(ctx, false); return; }
        s_view = ASK_WIFI;
    } else if (s_wait_wifi) {
        s_wait_wifi = false;
        if (wr_online()) (void)start(ctx, s_after_wifi);
        else s_message = "Wi-Fi 未连接";
    } else if (s_view == SHELF || s_view == ACCOUNT) {
        request_silent_check();
    }
}

static app_redraw_t nav_reselect(app_ctx_t *ctx) {
    (void)ctx;
    /* Re-tapping the WeRead tab must not tear down an in-flight cache/sync. */
    if (s_view == WORK || wr_busy()) return APP_REDRAW_NONE;
    s_page = 0;
    s_view = SHELF;
    s_message = NULL;
    s_has_retry = false;
    close_menus();
    refresh_shelf();
    request_silent_check();
    return APP_REDRAW_PAGE;
}

static app_redraw_t stop_connecting(void);
static void leave(app_ctx_t *ctx) {
    if (s_view == CONNECTING) (void)stop_connecting();
    (void)ctx;
    if (s_view == SEARCH) {
        ui_keyboard_end();
        s_view = SHELF;
    }
    if (s_silent_check) {
        wr_cancel();
        s_silent_check = false;
    } else if (s_view == WORK || wr_busy()) {
        /* Leaving the page stops the job; log so mid-cache exits are diagnosable. */
        ESP_LOGW("WEREAD", "leave while busy view=%d job=%d — cancelling", (int)s_view, (int)s_job);
        wr_cancel();
        s_view = SHELF;
    }
    close_menus();
    free(s_cover_pixels);
    s_cover_pixels = NULL;
}

static EpdRect action_rect(int i) { return (EpdRect){96, 390 + i * 99, 492, 76}; }
static EpdRect retry_rect(void) { return (EpdRect){190, 566, 300, 68}; }
/* 右上排序/账户信息比原生「管理」更长，使用加宽矩形避免截断。 */
static EpdRect sort_rect(void) { return (EpdRect){400, 94, 128, 54}; }
static EpdRect account_rect(void) { return (EpdRect){536, 94, 132, 54}; }
static EpdRect category_hit_rect(void) { return (EpdRect){24, 79, 300, 74}; }
static EpdRect category_menu_rect(void) { return (EpdRect){36, 158, 360, 16 + WR_CAT_COUNT * 83}; }
static EpdRect category_row_rect(int row) {
    EpdRect box = category_menu_rect();
    return (EpdRect){box.x + 8, box.y + 8 + row * 83, box.width - 16, 79};
}
static EpdRect sort_menu_panel(void) { return (EpdRect){378, 160, 270, 312}; }
static EpdRect sort_menu_row(int row) { return (EpdRect){390, 172 + row * 70, 246, 70}; }
static EpdRect account_menu_panel(void) { return (EpdRect){398, 160, 270, 172}; }
static EpdRect account_menu_row(int row) { return (EpdRect){410, 172 + row * 70, 246, 70}; }
static EpdRect search_rect(void) {
    int search_width = ui_text_fixed_width_px(22, "搜索");
    return (EpdRect){230, 1006, search_width + 49, 50};
}
static EpdRect search_clear_rect(void) {
    EpdRect r = search_rect();
    r.width = 40;
    return r;
}
static EpdRect page_label_rect(void) {
    EpdRect search = search_rect();
    return (EpdRect){search.x + search.width + 8, 1006, 470 - (search.x + search.width + 8), 50};
}

static void shelf_title_fit(const char *src, char dst[160], int px, int width) {
    size_t used = 0;
    dst[0] = 0;
    while (src[used]) {
        unsigned char c = (unsigned char)src[used];
        size_t bytes = (c < 0x80) ? 1 : (c < 0xe0) ? 2 : (c < 0xf0) ? 3 : 4;
        size_t remain = strlen(src + used);
        if (bytes > remain) bytes = 1;
        size_t next = used + bytes;
        bool more = src[next] != 0;
        char trial[160];
        if (next + sizeof("…") > sizeof(trial)) break;
        memcpy(trial, src, next);
        if (more) memcpy(trial + next, "…", sizeof("…")); else trial[next] = 0;
        if (ui_text_fixed_context_width_px(px, trial, src) > width) break;
        memcpy(dst, trial, strlen(trial) + 1);
        used = next;
    }
    if (src[used] && !dst[0] && ui_text_fixed_context_width_px(px, "…", src) <= width)
        memcpy(dst, "…", sizeof("…"));
}

static void button(uint8_t *fb, EpdRect r, const char *label, bool enabled) {
    ui_fill_round_rect(fb, r, 16, enabled ? UI_GRAY_WHITE : 0xe0);
    ui_draw_control_frame(fb, r, 16, enabled ? 0x50 : 0xa0);
    if (enabled) ui_text_box(fb, (EpdRect){r.x + 8, r.y + 4, r.width - 16, r.height - 8}, 30, label, EPD_DRAW_ALIGN_CENTER, false);
    else ui_text_fixed_ink_vc(fb, r.x + r.width / 2, r.y + r.height / 2, ui_text_effective_px(30), label, EPD_DRAW_ALIGN_CENTER, 0x80);
}

static void title(uint8_t *fb, const char *label) {
    ui_text_box(fb, (EpdRect){36, 86, 370, 70}, 48, label, EPD_DRAW_ALIGN_LEFT, false);
}

static void draw_cover(uint8_t *fb, const wr_book_t *book, bool cached, EpdRect rect) {
    if (s_cover_pixels && wr_cover_get(book, s_cover_pixels)) {
        for (int y = 0; y < rect.height; ++y) {
            const uint8_t *row = s_cover_pixels + (size_t)(y * BOOK_COVER_H / rect.height) * BOOK_COVER_W;
            for (int x = 0; x < rect.width; ++x) epd_draw_pixel(rect.x + x, rect.y + y, row[x * BOOK_COVER_W / rect.width], fb);
        }
    } else {
        if (cached) wr_preview_request(book);
        ui_fill_rect_fast(rect, 0xe0, fb);
        ui_draw_icon(fb, rect.x + rect.width / 2, rect.y + rect.height / 2, rect.width / 2, UI_ICON_BOOK_OPEN, 0x60);
    }
    ui_draw_round_rect(fb, rect, 0, UI_GRAY_BLACK);
}

static void draw_category_header(uint8_t *fb) {
    char name[160];
    snprintf(name, sizeof(name), "%s", category_title());
    int px = ui_text_effective_px(48);
    int width = ui_text_fixed_width_px(px, name);
    if (width > 244) {
        shelf_title_fit(category_title(), name, px, 244);
        width = ui_text_fixed_width_px(px, name);
    }
    ui_text(fb, 36, 90, 52, name, EPD_DRAW_ALIGN_LEFT, false);
    ui_draw_icon(fb, 36 + width + 27, 120, 26,
                 s_open_menu == WR_MENU_CATEGORY ? UI_ICON_CHEVRON_UP : UI_ICON_CHEVRON_DOWN, UI_GRAY_BLACK);
}

static void draw_sort_header(uint8_t *fb) {
    EpdRect r = sort_rect();
    bool pressed = s_pressed == 0;
    if (pressed) ui_draw_pressed_round_rect(fb, r, 14);
    else ui_draw_choice_round_rect(fb, r, 14, false);
    ui_text_box(fb, (EpdRect){r.x + 8, r.y + 4, r.width - 34, r.height - 8}, 18, order_label(), EPD_DRAW_ALIGN_CENTER, false);
    ui_draw_icon(fb, r.x + r.width - 18, r.y + r.height / 2, 18,
                 s_open_menu == WR_MENU_SORT ? UI_ICON_CHEVRON_UP : UI_ICON_CHEVRON_DOWN, 0x30);
}

static void draw_account_header(uint8_t *fb) {
    EpdRect r = account_rect();
    bool pressed = s_pressed == 1;
    ui_fill_round_rect(fb, r, 18, UI_GRAY_WHITE);
    ui_draw_control_frame(fb, r, 18, 0x70);
    if (pressed) ui_draw_pressed_round_rect(fb, r, 18);
    ui_text_vc(fb, r.x + r.width / 2 - 8, r.y + r.height / 2 + (pressed ? 2 : 0), 18, "账户信息", EPD_DRAW_ALIGN_CENTER, false);
    ui_draw_icon(fb, r.x + r.width - 16, r.y + r.height / 2 + (pressed ? 2 : 0), 16,
                 s_open_menu == WR_MENU_ACCOUNT ? UI_ICON_CHEVRON_UP : UI_ICON_CHEVRON_DOWN, 0x30);
}

static void draw_category_menu(uint8_t *fb) {
    EpdRect box = category_menu_rect();
    ui_fill_round_rect(fb, box, 23, UI_GRAY_WHITE);
    ui_draw_control_frame(fb, box, 23, 0x50);
    for (int row = 0; row < WR_CAT_COUNT; ++row) {
        EpdRect r = category_row_rect(row);
        bool selected = s_category == row;
        if (selected) ui_fill_round_rect(fb, r, 16, 0xd0);
        ui_draw_icon(fb, r.x + 27, r.y + r.height / 2, 27, UI_ICON_LIBRARY_BIG, UI_GRAY_BLACK);
        ui_text_vc(fb, r.x + 54, r.y + r.height / 2, 28, s_category_labels[row], EPD_DRAW_ALIGN_LEFT, false);
        if (selected) epd_fill_circle(r.x + r.width - 20, r.y + r.height / 2, 4, UI_GRAY_BLACK, fb);
    }
}

static void draw_sort_menu(uint8_t *fb) {
    EpdRect panel = sort_menu_panel();
    ui_fill_round_rect(fb, panel, 18, UI_GRAY_WHITE);
    ui_draw_control_frame(fb, panel, 18, 0x70);
    static const char *const labels[] = {"最近阅读", "书名排序", "阅读进度"};
    static const int modes[] = {WR_ORDER_RECENT, WR_ORDER_TITLE, WR_ORDER_PROGRESS};
    for (int i = 0; i < 3; ++i) {
        EpdRect r = sort_menu_row(i);
        bool selected = s_order_mode == modes[i];
        if (selected) ui_fill_round_rect(fb, (EpdRect){r.x, r.y + 3, r.width, 64}, 12, 0xee);
        ui_text_box(fb, (EpdRect){r.x + 12, r.y + 12, 186, 46}, 27, labels[i], EPD_DRAW_ALIGN_LEFT, false);
        if (selected) {
            epd_draw_circle(615, r.y + 35, 9, 0x20, fb);
            epd_fill_circle(615, r.y + 35, 4, 0x20, fb);
        }
    }
    ui_hairline(fb, 390, 402, 222, 0xd0);
    for (int i = 0; i < 2; ++i) {
        EpdRect r = {390 + i * 124, 402, 122, 46};
        bool selected = s_order_desc == (i == 1);
        ui_fill_round_rect(fb, r, 13, selected ? UI_GRAY_BLACK : UI_GRAY_WHITE);
        ui_draw_control_frame(fb, r, 13, 0x60);
        ui_text_box(fb, ui_inset_rect(r, 5), 22, i ? "降序" : "升序", EPD_DRAW_ALIGN_CENTER, selected);
    }
}

static void draw_account_menu(uint8_t *fb) {
    EpdRect panel = account_menu_panel();
    ui_fill_round_rect(fb, panel, 18, UI_GRAY_WHITE);
    ui_draw_control_frame(fb, panel, 18, 0x70);
    static const char *const labels[] = {"同步书架", "账户"};
    for (int i = 0; i < 2; ++i) {
        EpdRect r = account_menu_row(i);
        ui_text_box(fb, (EpdRect){r.x + 12, r.y + 12, 220, 46}, 27, labels[i], EPD_DRAW_ALIGN_LEFT, false);
    }
}

static void draw_search_button(uint8_t *fb) {
    EpdRect r = search_rect();
    int search_width = r.width - 49;
    ui_draw_icon(fb, r.x + 18, r.y + r.height / 2, 26, s_query[0] ? UI_ICON_X : UI_ICON_SEARCH, 0x30);
    ui_text_fixed_vc(fb, r.x + 41 + search_width / 2, r.y + r.height / 2, 22, "搜索", EPD_DRAW_ALIGN_CENTER, false);
    if (s_query[0]) ui_hairline(fb, 1053, r.x + 41, search_width, 0x30);
}

static const char *empty_shelf_message(void) {
    if (!s_logged) return "请在账户中扫码登录";
    if (!s_total_count) return "点击账户信息同步获取书架";
    if (s_query[0]) return "未找到匹配的书籍";
    if (s_category == WR_CAT_CACHED) return "暂无已缓存书籍";
    if (s_category == WR_CAT_UNCACHED) return "暂无未缓存书籍";
    return "暂无书籍";
}

static void shelf(uint8_t *fb) {
    draw_category_header(fb);
    draw_sort_header(fb);
    draw_account_header(fb);
    bool list = app_settings_shelf_style() == 5;
    int slots = app_book_shelf_slots();
    if (slots > WR_SLOTS) slots = WR_SLOTS;
    for (int i = 0; i < slots && s_books[i].id[0]; ++i) {
        EpdRect r = app_book_shelf_slot(i), cover = app_book_shelf_cover(i);
        const char *cached = s_cached[i] ? "已缓存" : s_resume_done[i] ? "继续缓存" : "未缓存";
        char short_title[160];
        int title_px = ui_text_effective_px(24);
        if (title_px > 30) title_px = 30;
        shelf_title_fit(s_books[i].title, short_title, title_px, list ? 492 : r.width - 8);
        draw_cover(fb, &s_books[i], s_cached[i], cover);
        if (list) {
            ui_text_fixed_context_vc(fb, 114, r.y + 27, title_px, short_title, s_books[i].title, EPD_DRAW_ALIGN_LEFT, false);
            ui_text_box(fb, (EpdRect){114, r.y + 50, 365, 34}, 20, s_books[i].author, EPD_DRAW_ALIGN_LEFT, false);
            ui_text_box(fb, (EpdRect){479, r.y + 50, 150, 34}, 20, cached, EPD_DRAW_ALIGN_RIGHT, false);
            ui_hairline(fb, r.y + r.height - 1, r.x, r.width, 0xc0);
        } else {
            ui_text_fixed_context_vc(fb, r.x + r.width / 2, r.y + 242, title_px, short_title, s_books[i].title, EPD_DRAW_ALIGN_CENTER, false);
            ui_fill_round_rect(fb, (EpdRect){cover.x + 4, cover.y + 4, cover.width - 8, 39}, 7, 0xf0);
            ui_text_box(fb, (EpdRect){cover.x + 6, cover.y + 5, cover.width - 12, 37}, 18, cached, EPD_DRAW_ALIGN_CENTER, false);
        }
    }
    app_book_shelf_furniture(fb);
    if (!s_visible_count) ui_text_vc(fb, 342, 430, 28, empty_shelf_message(), EPD_DRAW_ALIGN_CENTER, false);
    char footer[72];
    if ((s_category != WR_CAT_ALL || s_query[0]) && s_total_count)
        snprintf(footer, sizeof(footer), "%d/%d·%d/%d", s_visible_count, s_total_count, s_page + 1, pages());
    else
        snprintf(footer, sizeof(footer), "%d本·%d/%d", s_visible_count, s_page + 1, pages());
    ui_pager_draw(fb, "", s_page, pages(), false, UI_PAGER_NONE);
    draw_search_button(fb);
    EpdRect label = page_label_rect();
    ui_text_fixed_vc(fb, label.x + label.width / 2, label.y + label.height / 2, 20, footer, EPD_DRAW_ALIGN_CENTER, false);
    if (s_open_menu == WR_MENU_CATEGORY) draw_category_menu(fb);
    if (s_open_menu == WR_MENU_SORT) draw_sort_menu(fb);
    if (s_open_menu == WR_MENU_ACCOUNT) draw_account_menu(fb);
}

static void draw_search(uint8_t *fb) {
    ui_clear_page(fb);
    ui_nav_status(fb);
    ui_nav_back(fb, 36, 79);
    ui_text_vc(fb, 342, 107, 34, "搜索图书", EPD_DRAW_ALIGN_CENTER, false);
    ui_text_vc(fb, 646, 107, 25, "搜索", EPD_DRAW_ALIGN_RIGHT, false);
    ui_text_input_draw(fb, &s_search_input, (EpdRect){UI_MARGIN, 200, ui_content_width(), 88}, UI_PX_BODY, false, NULL);
    ui_text_fixed_vc(fb, 36, 337, 23, "可输入中文、完整拼音、首字母或英文", EPD_DRAW_ALIGN_LEFT, false);
    ui_draw_button(fb, (EpdRect){36, 392, 180, 66}, "清空", false);
    ui_keyboard_draw(fb, UI_SYSTEM_KEYBOARD_TOP);
}

static bool action_enabled(int action) {
    static const bool cache_required[] = {true, false, true, true, false};
    if (cache_required[action] && !s_selected_cached) return false;
    return action == 0 || action == 4 || (s_logged && (action != 1 || !s_selected_cached));
}

static void search_begin(void) {
    close_menus();
    memcpy(s_search_draft, s_query, sizeof(s_query));
    ui_text_edit_init(&s_search_input, s_search_draft, sizeof(s_search_draft));
    ui_keyboard_begin(&s_search_input, false);
    s_view = SEARCH;
}

static void cache_action_label(char out[48]) {
    if (!s_selected.words) {
        snprintf(out, 48, "缓存书籍");
        return;
    }
    uint64_t bytes = (uint64_t)s_selected.words * 2ull;
    if (bytes >= 1024ull * 1024ull) {
        unsigned long long mb = (bytes + 512ull * 1024ull) / (1024ull * 1024ull);
        if (!mb) mb = 1;
        snprintf(out, 48, "缓存书籍 · 约%lluMB", mb);
    } else {
        unsigned long long kb = (bytes + 512ull) / 1024ull;
        if (!kb) kb = 1;
        snprintf(out, 48, "缓存书籍 · 约%lluKB", kb);
    }
}

static void search_finish(bool apply) {
    ui_keyboard_end();
    s_view = SHELF;
    if (apply) {
        memcpy(s_query, s_search_draft, sizeof(s_query));
        s_page = 0;
        mark_visible_dirty();
        refresh_shelf();
    }
    memset(s_search_draft, 0, sizeof(s_search_draft));
    ui_text_edit_init(&s_search_input, s_search_draft, sizeof(s_search_draft));
}

static app_redraw_t search_clear(void) {
    if (!s_query[0]) return APP_REDRAW_NONE;
    s_query[0] = 0;
    s_page = 0;
    mark_visible_dirty();
    refresh_shelf();
    return APP_REDRAW_PAGE;
}

static void render(app_ctx_t *ctx, uint8_t *fb) {
    (void)ctx;
    if (s_view == SEARCH) { draw_search(fb); return; }
    ui_clear_page(fb);
    if ((s_view == SHELF || s_view == ACTIONS) && app_settings_shelf_style() != 5) ui_root_background(fb);
    ui_nav_status(fb);
    if (s_view == SHELF || s_view == ACTIONS) shelf(fb);
    if (s_view == ACCOUNT || s_view == LOGOUT) {
        title(fb, "微信读书账户");
        uint32_t today;
        uint64_t total;
        bool logged = wr_account(NULL, &today, &total);
        char stats[96];
        ui_text_vc(fb, 342, 263, 30, logged ? "已登录" : "未登录", EPD_DRAW_ALIGN_CENTER, false);
        snprintf(stats, sizeof(stats), "今日上报  %u 分 %u 秒", (unsigned)today / 60, (unsigned)today % 60);
        ui_text_vc(fb, 342, 351, 27, stats, EPD_DRAW_ALIGN_CENTER, false);
        snprintf(stats, sizeof(stats), "累计上报  %llu 分 %llu 秒", (unsigned long long)(total / 60), (unsigned long long)(total % 60));
        ui_text_vc(fb, 342, 436, 27, stats, EPD_DRAW_ALIGN_CENTER, false);
        button(fb, action_rect(2), logged ? "退出登录" : "扫码登录", true);
        button(fb, action_rect(3), "返回书架", true);
    }
    if (s_view == ACTIONS || s_view == ASK_WIFI || s_view == LOGOUT) {
        EpdRect box = {58, 268, 568, 657};
        ui_fill_round_rect(fb, box, 20, UI_GRAY_WHITE);
        ui_draw_control_frame(fb, box, 20, 0x50);
        const char *heading = s_view == ASK_WIFI ? (s_wifi_open ? "正在连接 Wi-Fi…" : "是否启用阅读时长上报") :
                              s_view == LOGOUT ? "是否保留所有缓存书籍" : s_selected.title;
        ui_text_box(fb, (EpdRect){83, 298, 518, 75}, 32, heading, EPD_DRAW_ALIGN_CENTER, false);
        if (s_view == ACTIONS) {
            char cache_label[48];
            if (s_resume_chapter)
                snprintf(cache_label, sizeof(cache_label), "继续缓存 · %u / %u 章", s_resume_chapter, s_resume_count);
            else cache_action_label(cache_label);
            const char *actions[5] = {"阅读书籍", cache_label, "上传本地进度", "下载云端进度", "关闭"};
            for (int i = 0; i < 5; ++i) button(fb, action_rect(i), actions[i], action_enabled(i));
        } else if (s_view == ASK_WIFI) {
            button(fb, action_rect(0), "启用，连接 Wi-Fi", true);
            button(fb, action_rect(1), "不启用，继续阅读", true);
            button(fb, action_rect(2), "取消", true);
        } else {
            button(fb, action_rect(0), "保留并退出", true);
            button(fb, action_rect(1), "删除并退出", true);
            button(fb, action_rect(2), "取消", true);
        }
    }
    if (s_view == DISCARD) {
        title(fb, "微信读书");
        ui_text_vc(fb, 342, 280, 27, s_restart_changed ? "目录已更新，重新缓存？" : "删除已下载的章节？", EPD_DRAW_ALIGN_CENTER, false);
        button(fb, action_rect(0), s_restart_changed ? "重新缓存" : "删除缓存进度", true);
        button(fb, action_rect(1), "保留进度并返回", true);
    }
    if (s_view == CONNECTING) {
        title(fb, "微信读书");
        ui_text_vc(fb,342,410,30,"正在连接已保存的 Wi-Fi…",EPD_DRAW_ALIGN_CENTER,false);
        button(fb, action_rect(4), "取消", true);
    }
    if (s_view == WORK) {
        title(fb, "微信读书");
        static const char *const labels[] = {"请用微信扫码登录", "正在同步书架", "正在缓存图文", "正在上传本地进度", "正在下载云端进度", "正在上报阅读时长", "正在验证登录状态"};
        ui_text_vc(fb, 342, 228, 29, s_reconnecting ? "网络中断，正在自动重连…" : labels[s_job], EPD_DRAW_ALIGN_CENTER, false);
        if (s_qr[0]) ui_wifi_qr_draw(fb, (EpdRect){137, 300, 410, 410});
        if (s_job == WR_CACHE)
            ui_text_box(fb, (EpdRect){60,300,564,110}, 30, s_selected.title, EPD_DRAW_ALIGN_CENTER, false);
        if (s_total || s_job == WR_SYNC) {
            char progress[64];
            if (s_job == WR_SYNC && !s_total) snprintf(progress, sizeof(progress), "正在连接并获取书架数据…");
            else if (s_job == WR_SYNC) snprintf(progress, sizeof(progress), "正在保存书架 · %u / %u 本", s_done, s_total);
            else if (s_job == WR_CACHE)
                snprintf(progress, sizeof(progress), "已保存 %u / %u 章", s_done, s_total);
            else snprintf(progress, sizeof(progress), "%u / %u", s_done, s_total);
            EpdRect bar = {122, 482, 440, 24};
            ui_fill_round_rect(fb, bar, 12, 0xd8);
            unsigned pct = !s_total ? 0 : s_done >= s_total ? 100 : (unsigned)(((uint64_t)s_done * 100u) / s_total);
            int fill = (int)((bar.width - 4) * pct / 100u);
            if (fill > 0) ui_fill_round_rect(fb, (EpdRect){bar.x + 2, bar.y + 2, fill, bar.height - 4}, 10, 0x50);
            ui_text_vc(fb, 342, 542, 30, progress, EPD_DRAW_ALIGN_CENTER, false);
        }
        if (s_job == WR_CACHE) {
            if (s_total && !s_reconnecting) {
                char stage[64];
                if (s_done < s_total) snprintf(stage, sizeof(stage), "正在下载第 %u 章", s_done+1);
                else snprintf(stage, sizeof(stage), "正在校验书籍…");
                ui_text_vc(fb, 342, 602, 25, stage, EPD_DRAW_ALIGN_CENTER, false);
            }
            button(fb, action_rect(3), "暂停", true);
        }
        button(fb, action_rect(4), "取消", true);
    }
    /* Status messages are modal: keep them off the shelf artwork so covers and
     * text never show through the notification.  A tap dismisses the notice. */
    if (s_message) {
        EpdRect notice = {72, 430, 540, 230};
        ui_fill_round_rect(fb, notice, 22, UI_GRAY_WHITE);
        ui_draw_control_frame(fb, notice, 22, 0x50);
        ui_text_vc(fb, 342, s_has_retry ? 468 : 480, 27, "微信读书", EPD_DRAW_ALIGN_CENTER, false);
        // 失败时留一个重试入口：缓存中断后不必退出弹窗重来。
        ui_text_box(fb, (EpdRect){104, s_has_retry ? 496 : 520, 476, s_has_retry ? 56 : 64}, 25, s_message,
                    EPD_DRAW_ALIGN_CENTER, false);
        if (s_has_retry) {
            button(fb, retry_rect(), "重试", true);
            ui_text_vc(fb, 342, 640, 18, "轻点其它位置关闭", EPD_DRAW_ALIGN_CENTER, false);
        } else {
            ui_text_vc(fb, 342, 622, 20, "轻点任意位置关闭", EPD_DRAW_ALIGN_CENTER, false);
        }
    }
    ui_nav_draw(fb, UI_TAB_WEREAD);
}

static app_redraw_t activate(app_ctx_t *ctx, int index);

static app_redraw_t tick(app_ctx_t *ctx) {
    if (s_view == SEARCH) {
        bool held = ctx->touch && ctx->touch->touched;
        if (ui_keyboard_hold_tick(held, ctx->touch ? ctx->touch->x : 0,
                                  ctx->touch ? ctx->touch->y : 0, ctx->now_ms) == UI_KEYBOARD_CHANGED)
            return APP_REDRAW_PAGE;
        if (ui_keyboard_idle_tick(held, ctx->now_ms) == UI_KEYBOARD_CHANGED) return APP_REDRAW_PAGE;
    }
    if (s_view == CONNECTING) {
        wr_network_t net = wr_network_state();
        if (net == WR_NET_CONNECTING || net == WR_NET_RECONNECTING) return APP_REDRAW_NONE;
        s_view = s_wifi_open ? ASK_WIFI : SHELF;
        if (wr_online()) {
            if (s_wifi_open) { s_wifi_open = false; open_book(ctx, false); return APP_REDRAW_NONE; }
            s_wait_wifi = false;
            return start(ctx, s_after_wifi);
        }
        if (net == WR_NET_FAILED || net == WR_NET_NEED_SETUP) {
            app_transfer_request_wifi_then_return();
            ctx->request_app = &app_transfer;
            return APP_REDRAW_NONE;
        }
        s_wifi_open = s_wait_wifi = false;
        s_message = "Wi-Fi 连接已停止";
        return APP_REDRAW_PAGE;
    }
    if (s_wifi_open && s_view == ASK_WIFI && wr_online()) {
        s_wifi_open = false;
        open_book(ctx, false);
        return APP_REDRAW_NONE;
    }
    if (s_logged && !wr_online()) s_check_pending = true;
    if (s_check_pending && !s_silent_check && s_view == SHELF && wr_online() &&
        wr_status(NULL, 0, NULL, NULL) != WR_BUSY &&
        esp_timer_get_time() >= s_check_fail_until_us &&
        !session_verified_recently()) {
        s_check_pending = false;
        request_silent_check();
    }
    if (s_pressed >= 0 && ctx->now_ms >= s_pressed_until) {
        const int pending = s_pending_action;
        s_pressed = -1;
        s_pending_action = -1;
        if (pending == 0) {
            s_open_menu = s_open_menu == WR_MENU_SORT ? WR_MENU_NONE : WR_MENU_SORT;
            return APP_REDRAW_PAGE;
        }
        if (pending == 1) {
            s_open_menu = s_open_menu == WR_MENU_ACCOUNT ? WR_MENU_NONE : WR_MENU_ACCOUNT;
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_PAGE;
    }
    unsigned done, total;
    char qr[sizeof(s_qr)];
    wr_result_t status = wr_status(qr, sizeof(qr), &done, &total);
    if (s_silent_check) {
        if (status == WR_BUSY) return APP_REDRAW_NONE;
        s_silent_check = false;
        session_verification_result(status);
        if (status == WR_EXPIRED) {
            s_view = ACCOUNT;
            s_message = "登录已失效，请重新扫码";
            refresh_shelf();
            return APP_REDRAW_PAGE;
        }
        if (status == WR_FAILED || status == WR_CANCELLED)
            s_check_fail_until_us = esp_timer_get_time() + WR_CHECK_FAIL_BACKOFF_US;
        return APP_REDRAW_NONE;
    }
    if (s_view == WORK) {
        if (status != WR_BUSY) {
            ui_wifi_qr_clear();
            if (status == WR_OK && s_job == WR_LOGIN) {
                session_verification_result(status);
                s_view = ACCOUNT;
                /* Defer shelf rebuild until sync finishes; scanning stale indexes
                 * right after QR login fights the large /web/shelf/sync download. */
                mark_visible_dirty();
                return start(ctx, WR_SYNC);
            }
            session_verification_result(status);
            if (status == WR_OK && s_job == WR_CACHE) book_store_notify_changed();
            if (s_job == WR_CHECK) {
                s_view = status == WR_EXPIRED ? ACCOUNT : SHELF;
                s_message = status == WR_EXPIRED ? "登录已失效，请重新扫码" :
                            status == WR_OK ? NULL : wr_result_message();
                mark_visible_dirty();
                refresh_shelf();
                return APP_REDRAW_PAGE;
            }
            s_view = s_job == WR_LOGIN || status == WR_EXPIRED ? ACCOUNT : SHELF;
            if (status == WR_CHANGED || (status == WR_PAUSED && s_cancel_requested)) {
                s_message = NULL;
                s_restart_changed = status == WR_CHANGED;
                s_view = DISCARD;
                return APP_REDRAW_PAGE;
            }
            s_message = status == WR_OK ? "操作完成" : status == WR_EXPIRED ? "登录已失效，请重新扫码" :
                        status == WR_PAUSED ? "已暂停，稍后可继续缓存" : status == WR_CANCELLED ? "已取消" : wr_result_message();
            // 失败时给出重试入口；登录失败要重新扫码，不给一键重试。
            s_has_retry = status == WR_FAILED &&
                (s_job == WR_CACHE || s_job == WR_UPLOAD || s_job == WR_DOWNLOAD || s_job == WR_SYNC);
            if (s_has_retry) s_retry_job = s_job;
            mark_visible_dirty();
            refresh_shelf();
            return APP_REDRAW_PAGE;
        }
        if (strcmp(qr, s_qr)) {
            snprintf(s_qr, sizeof(s_qr), "%s", qr);
            if (*qr) (void)ui_wifi_qr_prepare_text(qr);
            return APP_REDRAW_PAGE;
        }
        bool reconnecting = wr_task_snapshot().network == WR_NET_RECONNECTING;
        bool changed = reconnecting != s_reconnecting;
        s_reconnecting = reconnecting;
        if (changed || total != s_total || (done != s_done &&
                (s_job != WR_CACHE || done == total || ctx->now_ms - s_progress_ms >= 2000))) {
            s_progress_ms = ctx->now_ms;
            s_done = done;
            s_total = total;
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (status == WR_EXPIRED && s_logged) {
        session_verification_result(status);
        mark_visible_dirty();
        refresh_shelf();
        s_message = "登录已失效，请重新扫码";
        return APP_REDRAW_PAGE;
    }
    return APP_REDRAW_NONE;
}

static app_redraw_t activate(app_ctx_t *ctx, int index) {
    if (s_view == ACTIONS) {
        if (!action_enabled(index)) return APP_REDRAW_NONE;
        if (index == 4) { s_view = SHELF; return APP_REDRAW_PAGE; }
        if (index != 0) return start(ctx, index == 1 ? WR_CACHE : index == 2 ? WR_UPLOAD : WR_DOWNLOAD);
        if (!wr_book_path(&s_selected, s_open)) { refresh_shelf(); s_view = SHELF; return APP_REDRAW_PAGE; }
        s_from_home = false;
        s_back_to_weread = true;
        if (s_logged && !wr_online()) { s_view = ASK_WIFI; return APP_REDRAW_PAGE; }
        open_book(ctx, false);
        return APP_REDRAW_NONE;
    }
    if (s_view == ASK_WIFI) {
        if (index == 0) { s_wifi_open = true; connect_wifi(ctx); return APP_REDRAW_PAGE; }
        s_wifi_open = false;
        if (index == 1) { open_book(ctx, true); return APP_REDRAW_NONE; }
        s_open[0] = 0;
        s_view = SHELF;
        if (!s_back_to_weread) { ctx->request_return = true; return APP_REDRAW_NONE; }
        return APP_REDRAW_PAGE;
    }
    if (s_view == LOGOUT) {
        if (index == 2) { s_view = ACCOUNT; return APP_REDRAW_PAGE; }
        if (!wr_logout(index == 1)) { s_message = "退出失败，请重试"; return APP_REDRAW_PAGE; }
        s_session_verified_us = 0;
        if (index == 1) book_store_notify_changed();
        s_message = NULL;
        s_view = ACCOUNT;
        mark_visible_dirty();
        refresh_shelf();
        return APP_REDRAW_PAGE;
    }
    return APP_REDRAW_NONE;
}

static app_redraw_t handle_open_menu(app_ctx_t *ctx, int x, int y) {
    if (s_open_menu == WR_MENU_CATEGORY) {
        EpdRect box = category_menu_rect();
        if (ui_rect_hit(box, x, y)) {
            for (int row = 0; row < WR_CAT_COUNT; ++row) {
                if (!ui_rect_hit(category_row_rect(row), x, y)) continue;
                s_category = row;
                s_page = 0;
                close_menus();
                mark_visible_dirty();
                refresh_shelf();
                return APP_REDRAW_PAGE;
            }
            return APP_REDRAW_NONE;
        }
        close_menus();
        return APP_REDRAW_PAGE;
    }
    if (s_open_menu == WR_MENU_SORT) {
        EpdRect panel = sort_menu_panel();
        if (ui_rect_hit(panel, x, y)) {
            static const int modes[] = {WR_ORDER_RECENT, WR_ORDER_TITLE, WR_ORDER_PROGRESS};
            for (int i = 0; i < 3; ++i) {
                if (!ui_rect_hit(sort_menu_row(i), x, y)) continue;
                s_order_mode = modes[i];
                s_page = 0;
                close_menus();
                mark_visible_dirty();
                refresh_shelf();
                return APP_REDRAW_PAGE;
            }
            for (int i = 0; i < 2; ++i) {
                EpdRect r = {390 + i * 124, 402, 122, 46};
                if (!ui_rect_hit(r, x, y)) continue;
                s_order_desc = (i == 1);
                s_page = 0;
                close_menus();
                mark_visible_dirty();
                refresh_shelf();
                return APP_REDRAW_PAGE;
            }
            return APP_REDRAW_NONE;
        }
        close_menus();
        return APP_REDRAW_PAGE;
    }
    if (s_open_menu == WR_MENU_ACCOUNT) {
        EpdRect panel = account_menu_panel();
        if (ui_rect_hit(panel, x, y)) {
            if (ui_rect_hit(account_menu_row(0), x, y)) {
                close_menus();
                if (s_logged) return start(ctx, WR_SYNC);
                s_view = ACCOUNT;
                s_message = "请先登录";
                s_has_retry = false;
                return APP_REDRAW_PAGE;
            }
            if (ui_rect_hit(account_menu_row(1), x, y)) {
                close_menus();
                s_view = ACCOUNT;
                s_message = NULL;
                s_has_retry = false;
                return APP_REDRAW_PAGE;
            }
            return APP_REDRAW_NONE;
        }
        close_menus();
        return APP_REDRAW_PAGE;
    }
    return APP_REDRAW_NONE;
}

static app_redraw_t stop_connecting(void) {
    wr_network_cancel();
    s_view = s_wifi_open ? ASK_WIFI : SHELF;
    s_wifi_open = s_wait_wifi = false;
    return APP_REDRAW_PAGE;
}

static app_redraw_t gesture(app_ctx_t *ctx, const ui_gesture_event_t *event) {
    const int x = event->x0, y = event->y0;
    if (s_view == SEARCH) {
        if (event->type == UI_GESTURE_PRESS) {
            ui_keyboard_hold_start(x, y, UI_SYSTEM_KEYBOARD_TOP, ctx->now_ms);
            return ui_keyboard_press(x, y, UI_SYSTEM_KEYBOARD_TOP, ctx->now_ms) ? APP_REDRAW_PAGE : APP_REDRAW_NONE;
        }
        if (event->type == UI_GESTURE_SWIPE_L || event->type == UI_GESTURE_SWIPE_R) {
            bool feedback = ui_keyboard_release();
            if (ui_keyboard_page(event->type == UI_GESTURE_SWIPE_L ? 1 : -1) || feedback) return APP_REDRAW_PAGE;
            return APP_REDRAW_NONE;
        }
        if (event->type != UI_GESTURE_TAP) {
            if (event->type != UI_GESTURE_LONG_PRESS && ui_keyboard_release()) return APP_REDRAW_PAGE;
            return APP_REDRAW_NONE;
        }
        if (y < 160 && x < 160) { search_finish(false); return APP_REDRAW_PAGE; }
        if (ui_text_input_tap(&s_search_input, (EpdRect){UI_MARGIN, 200, ui_content_width(), 88},
                              UI_PX_BODY, false, NULL, x, y)) return APP_REDRAW_PAGE;
        if (ui_rect_hit((EpdRect){36, 392, 180, 66}, x, y)) {
            s_search_draft[0] = 0;
            ui_text_edit_init(&s_search_input, s_search_draft, sizeof(s_search_draft));
            ui_keyboard_begin(&s_search_input, false);
            return APP_REDRAW_PAGE;
        }
        ui_keyboard_result_t result = ui_keyboard_tap(x, y, UI_SYSTEM_KEYBOARD_TOP, ctx->now_ms);
        if (result == UI_KEYBOARD_DONE || (y < 160 && x > 510 && !ui_keyboard_pending())) {
            search_finish(true);
            return APP_REDRAW_PAGE;
        }
        if (result == UI_KEYBOARD_CHANGED) return APP_REDRAW_PAGE;
        return APP_REDRAW_NONE;
    }
    if (s_view == SHELF && s_open_menu == WR_MENU_NONE &&
        (event->type == UI_GESTURE_SWIPE_U || event->type == UI_GESTURE_SWIPE_D)) {
        int page = s_page + (event->type == UI_GESTURE_SWIPE_U ? 1 : -1);
        if (page >= 0 && page < pages()) { s_page = page; refresh_shelf(); return APP_REDRAW_PAGE; }
    }
    if (event->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;
    if (s_view == CONNECTING)
        return ui_rect_hit(action_rect(4), x, y) ? stop_connecting() : APP_REDRAW_NONE;
    if (s_view == DISCARD) {
        bool discard = ui_rect_hit(action_rect(0), x, y);
        if (!discard && !ui_rect_hit(action_rect(1), x, y)) return APP_REDRAW_NONE;
        s_view = SHELF;
        if (discard && !wr_cache_discard(&s_selected)) s_message = "无法清理缓存进度，请检查 SD 卡";
        else if (discard && s_restart_changed) return start(ctx, WR_CACHE);
        mark_visible_dirty();
        refresh_shelf();
        return APP_REDRAW_PAGE;
    }
    if (s_message && s_view != WORK) {
        const bool retry = s_has_retry && ui_rect_hit(retry_rect(), x, y);
        const wr_job_t job = s_retry_job;
        s_message = NULL;
        s_has_retry = false;
        if (retry) return start(ctx, job);
        return APP_REDRAW_PAGE;
    }
    if (s_view == WORK) {
        if (s_job == WR_CACHE && (ui_rect_hit(action_rect(3),x,y) || ui_rect_hit(action_rect(4),x,y))) {
            s_cancel_requested = ui_rect_hit(action_rect(4),x,y);
            wr_cache_pause();
            s_message = "正在暂停…";
            return APP_REDRAW_PAGE;
        }
        if (ui_rect_hit(action_rect(4), x, y)) { wr_cancel(); s_message = "正在取消"; return APP_REDRAW_PAGE; }
        return APP_REDRAW_NONE;
    }
    if (s_view == ACTIONS || s_view == ASK_WIFI || s_view == LOGOUT) {
        for (int i = 0; i < (s_view == ACTIONS ? 5 : 3); ++i) if (ui_rect_hit(action_rect(i), x, y)) return activate(ctx, i);
        return APP_REDRAW_NONE;
    }
    int tab = ui_nav_hit(x, y);
    if (tab >= 0) { close_menus(); ui_nav_request(ctx, tab); return APP_REDRAW_NONE; }
    if (s_view == ACCOUNT) {
        if (ui_rect_hit(action_rect(2), x, y)) {
            if (!s_logged) return start(ctx, WR_LOGIN);
            s_view = LOGOUT;
            return APP_REDRAW_PAGE;
        }
        if (ui_rect_hit(action_rect(3), x, y)) { s_view = SHELF; s_message = NULL; return APP_REDRAW_PAGE; }
        return APP_REDRAW_NONE;
    }
    if (s_open_menu != WR_MENU_NONE) return handle_open_menu(ctx, x, y);
    if (ui_rect_hit(category_hit_rect(), x, y)) {
        s_open_menu = WR_MENU_CATEGORY;
        return APP_REDRAW_PAGE;
    }
    if (ui_rect_hit(account_rect(), x, y)) {
        s_pressed = 1; s_pressed_until = ctx->now_ms + 140; s_pending_action = 1;
        return APP_REDRAW_PAGE;
    }
    if (ui_rect_hit(sort_rect(), x, y)) {
        s_pressed = 0; s_pressed_until = ctx->now_ms + 140; s_pending_action = 0;
        return APP_REDRAW_PAGE;
    }
    if (s_query[0] && ui_rect_hit(search_clear_rect(), x, y)) return search_clear();
    if (ui_rect_hit(search_rect(), x, y)) { search_begin(); return APP_REDRAW_PAGE; }
    int pager = ui_pager_hit(x, y);
    if (pager >= 0) {
        int next = ui_pager_target(pager, s_page, pages());
        if (next != s_page) { s_page = next; refresh_shelf(); return APP_REDRAW_PAGE; }
        return APP_REDRAW_NONE;
    }
    int slots = app_book_shelf_slots();
    if (slots > WR_SLOTS) slots = WR_SLOTS;
    for (int i = 0; i < slots && s_books[i].id[0]; ++i) if (ui_rect_hit(app_book_shelf_slot(i), x, y)) {
        int vis = s_page * slots + i;
        s_selected = s_books[i];
        s_selected_index = (vis >= 0 && vis < s_visible_count) ? (unsigned)s_visible_index[vis] : (unsigned)vis;
        s_selected_cached = s_cached[i];
        s_resume_chapter = s_resume_done[i];
        s_resume_count = s_resume_total[i];
        s_view = ACTIONS;
        s_message = NULL;
        close_menus();
        return APP_REDRAW_PAGE;
    }
    return APP_REDRAW_NONE;
}

static bool root(app_ctx_t *ctx) { (void)ctx; return s_view == SHELF; }
static bool navigation(app_ctx_t *ctx) {
    (void)ctx;
    /* Hide/disable bottom tabs for WORK and any leftover busy worker so a stray
     * home-tab hit cannot leave() and cancel mid-cache. */
    if (s_view == WORK || wr_busy()) return false;
    return s_view == SHELF || s_view == ACCOUNT;
}
static app_redraw_t back(app_ctx_t *ctx) {
    if (s_view == CONNECTING) return stop_connecting();
    if (s_view == SEARCH) {
        if (ui_keyboard_pending()) return APP_REDRAW_NONE;
        search_finish(false);
        return APP_REDRAW_PAGE;
    }
    if (s_open_menu != WR_MENU_NONE) { close_menus(); return APP_REDRAW_PAGE; }
    if (s_view == ASK_WIFI || s_view == LOGOUT) return activate(ctx, 2);
    if (s_view == DISCARD) {
        s_view = SHELF;
        mark_visible_dirty();
        refresh_shelf();
        return APP_REDRAW_PAGE;
    }
    if (s_view == WORK) {
        if (s_job == WR_CACHE) wr_cache_pause();
        else wr_cancel();
        return APP_REDRAW_NONE;
    }
    if (s_view == SHELF) { ui_nav_request(ctx, UI_TAB_HOME); return APP_REDRAW_NONE; }
    s_view = SHELF;
    return APP_REDRAW_PAGE;
}
static app_redraw_t key(app_ctx_t *ctx, int key) { return key == 1 ? back(ctx) : APP_REDRAW_NONE; }
static void media(app_ctx_t *ctx) { (void)ctx; mark_visible_dirty(); refresh_shelf(); }
static void lost(app_ctx_t *ctx) {
    /* Brief SD health blips must not abort an in-flight cache/sync. The worker
     * already surfaces real IO failures; cancel only idle silent checks. */
    if (s_silent_check) {
        wr_cancel();
        s_silent_check = false;
    } else if (s_view != WORK && wr_status(NULL, 0, NULL, NULL) != WR_BUSY) {
        wr_cancel();
    }
    media(ctx);
}
static void locking(app_ctx_t *ctx) {
    if (s_view == CONNECTING) (void)stop_connecting();
    (void)ctx;
    if (s_view == SEARCH) { ui_keyboard_end(); s_view = SHELF; }
    if (s_silent_check) {
        wr_cancel();
        s_silent_check = false;
    }
    if (s_view == WORK) {
        if (s_job == WR_CACHE) wr_cache_pause();
        else wr_cancel();
    }
    close_menus();
}

const app_desc_t app_weread = {
    .title = "微信读书", .detail = "微信读书书架", .enter_full = true,
    .persistent_navigation = true, .navigation_visible = navigation, .navigation_enabled = navigation,
    .main_page_visible = root,
    .on_enter = enter, .on_exit = leave, .on_tick = tick, .render = render,
    .on_nav_reselect = nav_reselect,
    .on_gesture = gesture, .on_key = key, .on_media_lost = lost, .on_media_ready = media,
    .on_before_lock = locking,
};
