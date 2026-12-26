/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 * 中文：卸载本机 FAT 后用 TinyUSB MSC 向电脑共享 TF 卡，退出时重新挂载。
 * English: Unmount local FAT before sharing SD by TinyUSB MSC, then remount on exit.
 * 冻结：固件和电脑绝不同时挂载 TF 卡；主机弹出时也不自动挂载到第二路径；不自动格式化。
 * Frozen: Firmware and host never mount SD together, including host eject; never auto-format.
 */
#include "usb_storage.h"
#include "ui_avatar.h"
#include "book_cover_jobs.h"
#include "book_lock_collage.h"
#include "metalio_hw.h"
#include <stdlib.h>
#include <stdatomic.h>
#include "device/usbd_pvt.h"
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "read_pico_sd.h"
#include "read_pico_sd_msc.h"
#include "sdmmc_cmd.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "ttf_font.h"
#ifdef ESP_PLATFORM
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "device/dcd.h"
#include "soc/usb_dwc_struct.h"
#include "soc/hp_alive_sys_struct.h"
#include "soc/cnnt_sys_struct.h"
#include "soc/hp_sys_clkrst_struct.h"
#include "soc/usb_utmi_struct.h"
#endif

static const char *TAG = "usb_storage";
static sdmmc_card_t *s_card;
static tinyusb_msc_storage_handle_t s_storage;

static bool s_usb_ready, s_msc_ready;
static bool s_active;
static bool s_cleanup_pending;
enum { USB_RUNNING, USB_DRAINING, USB_PARKED };
static atomic_int s_usb_stop_state;
static atomic_bool s_usb_park_queued;

#ifdef ESP_PLATFORM
typedef struct {
    bool valid;
    bool dwc_valid;
    int gpio36;
    int chg_st1;
    uint8_t tud_flags;
    uint8_t tud_speed;
    uint32_t clkrst_otghs;
    uint32_t hp_alive_otghs;
    uint32_t cnnt_otg20;
    uint32_t cnnt_memlp;
    uint32_t gsnpsid;
    uint32_t ghwcfg2;
    uint32_t ghwcfg3;
    uint32_t ghwcfg4;
    uint32_t gdfifocfg;
    uint32_t grxfsiz;
    uint32_t dieptxf0;
    uint32_t gotgctl;
    uint32_t gusbcfg;
    uint32_t gahbcfg;
    uint32_t gintsts;
    uint32_t gintmsk;
    uint32_t dcfg;
    uint32_t dctl;
    uint32_t dsts;
    uint32_t pcgcctl;
    uint32_t daint;
    uint32_t daintmsk;
    uint32_t deachint;
    uint32_t doepctl0;
    uint32_t doepint0;
    uint32_t doeptsiz0;
    uint32_t doepdma0;
    uint32_t diepctl0;
    uint32_t diepint0;
    uint32_t dieptsiz0;
    uint32_t diepdma0;
} usb_diag_snap_t;

static usb_diag_snap_t s_diag_hs_check;
static usb_diag_snap_t s_diag_fs_check;
static usb_diag_snap_t s_diag_before_stop;
static int s_diag_start_stage;
static esp_err_t s_diag_start_err;
static bool s_diag_bvalid_forced;
static bool s_diag_bvalid_was_forced;
static bool s_diag_fs_fallback;
static char s_diag_lines[10][384];
static atomic_uint s_diag_gen;
static atomic_bool s_diag_replay_running;
static atomic_bool s_diag_session_active;
static atomic_bool s_hs_fallback_running;
static atomic_bool s_hs_fallback_cancel;
static atomic_uint s_ev_reset;
static atomic_uint s_ev_unplug;
static atomic_uint s_ev_susp;
static atomic_uint s_ev_res;
static atomic_uint s_ev_setup;
static atomic_uint s_ev_xfer;
static atomic_uint s_ev_func;

void tud_event_hook_cb(uint8_t rhport, uint32_t eventid, bool in_isr) {
    (void)rhport;
    (void)in_isr;
    switch (eventid) {
        case DCD_EVENT_BUS_RESET:
            atomic_fetch_add_explicit(&s_ev_reset, 1u, memory_order_relaxed);
            break;
        case DCD_EVENT_UNPLUGGED:
            atomic_fetch_add_explicit(&s_ev_unplug, 1u, memory_order_relaxed);
            break;
        case DCD_EVENT_SUSPEND:
            atomic_fetch_add_explicit(&s_ev_susp, 1u, memory_order_relaxed);
            break;
        case DCD_EVENT_RESUME:
            atomic_fetch_add_explicit(&s_ev_res, 1u, memory_order_relaxed);
            break;
        case DCD_EVENT_SETUP_RECEIVED:
            atomic_fetch_add_explicit(&s_ev_setup, 1u, memory_order_relaxed);
            break;
        case DCD_EVENT_XFER_COMPLETE:
            atomic_fetch_add_explicit(&s_ev_xfer, 1u, memory_order_relaxed);
            break;
        case USBD_EVENT_FUNC_CALL:
            atomic_fetch_add_explicit(&s_ev_func, 1u, memory_order_relaxed);
            break;
        default:
            break;
    }
}

static bool usb_otghs_regs_accessible(void) {
    return HP_SYS_CLKRST.usb_otghs_ctrl0.reg_usb_otghs_apb_clk_en &&
           HP_SYS_CLKRST.usb_otghs_ctrl0.reg_usb_otghs_sys_clk_en &&
           !CNNT_SYS_REG.sys_usb_otg20_ctrl.sys_usb_otg20_ahb_rst_en &&
           !CNNT_SYS_REG.sys_usb_otg20_ctrl.sys_usb_otg20_apb_rst_en;
}

static void usb_diag_capture(usb_diag_snap_t *out) {
    memset(out, 0, sizeof(*out));
    out->valid = true;
    out->gpio36 = gpio_get_level(GPIO_NUM_36);
    uint8_t st1 = 0;
    out->chg_st1 = (metalio_read(0x6b, 0x1e, &st1, 1) == ESP_OK) ? (int)st1 : -1;
    out->tud_flags = (uint8_t)((tud_inited() ? 1u : 0u) |
                               (tud_connected() ? 2u : 0u) |
                               (tud_mounted() ? 4u : 0u) |
                               (tud_suspended() ? 8u : 0u));
    out->tud_speed = (uint8_t)tud_speed_get();
    out->clkrst_otghs = HP_SYS_CLKRST.usb_otghs_ctrl0.val;
    out->hp_alive_otghs = HP_ALIVE_SYS.usb_otghs_ctrl.val;
    out->cnnt_otg20 = CNNT_SYS_REG.sys_usb_otg20_ctrl.val;
    out->cnnt_memlp = CNNT_SYS_REG.sys_usb_otghs_mem_lp_ctrl.val;
    if (usb_otghs_regs_accessible()) {
        out->dwc_valid = true;
        out->gsnpsid = USB_OTGHS.gsnpsid_reg.val;
        out->ghwcfg2 = USB_OTGHS.ghwcfg2_reg.val;
        out->ghwcfg3 = USB_OTGHS.ghwcfg3_reg.val;
        out->ghwcfg4 = USB_OTGHS.ghwcfg4_reg.val;
        out->gdfifocfg = USB_OTGHS.gdfifocfg_reg.val;
        out->grxfsiz = USB_OTGHS.grxfsiz_reg.val;
        out->dieptxf0 = USB_OTGHS.gnptxfsiz_reg.val;
        out->gotgctl = USB_OTGHS.gotgctl_reg.val;
        out->gusbcfg = USB_OTGHS.gusbcfg_reg.val;
        out->gahbcfg = USB_OTGHS.gahbcfg_reg.val;
        out->gintsts = USB_OTGHS.gintsts_reg.val;
        out->gintmsk = USB_OTGHS.gintmsk_reg.val;
        out->dcfg = USB_OTGHS.dcfg_reg.val;
        out->dctl = USB_OTGHS.dctl_reg.val;
        out->dsts = USB_OTGHS.dsts_reg.val;
        out->pcgcctl = USB_OTGHS.pcgcctl_reg.val;
        out->daint = USB_OTGHS.daint_reg.val;
        out->daintmsk = USB_OTGHS.daintmsk_reg.val;
        out->deachint = USB_OTGHS.deachint_reg.val;
        out->doepctl0 = USB_OTGHS.doepctl0_reg.val;
        out->doepint0 = USB_OTGHS.doepint0_reg.val;
        out->doeptsiz0 = USB_OTGHS.doeptsiz0_reg.val;
        out->doepdma0 = USB_OTGHS.doepdma0_reg.val;
        out->diepctl0 = USB_OTGHS.diepctl0_reg.val;
        out->diepint0 = USB_OTGHS.diepint0_reg.val;
        out->dieptsiz0 = USB_OTGHS.dieptsiz0_reg.val;
        out->diepdma0 = USB_OTGHS.diepdma0_reg.val;
    }
}

static void usb_diag_format_snap(char *line_sys, size_t sys_sz,
                                 char *line_dwc, size_t dwc_sz,
                                 char *line_ep0, size_t ep0_sz,
                                 const char *label, const usb_diag_snap_t *s) {
    if (!s->valid) {
        snprintf(line_sys, sys_sz, "USB_DIAG %s: <none>", label);
        line_dwc[0] = '\0';
        line_ep0[0] = '\0';
        return;
    }
    snprintf(line_sys, sys_sz,
             "USB_DIAG %s sys: g36=%d chg1e=%d tud=0x%x spd=%u clkrst=0x%08" PRIx32
             " alive=0x%08" PRIx32 " cnnt20=0x%08" PRIx32 " memlp=0x%08" PRIx32,
             label, s->gpio36, s->chg_st1, (unsigned)s->tud_flags, (unsigned)s->tud_speed,
             s->clkrst_otghs, s->hp_alive_otghs, s->cnnt_otg20, s->cnnt_memlp);
    if (!s->dwc_valid) {
        snprintf(line_dwc, dwc_sz, "USB_DIAG %s dwc: <inaccessible>", label);
        line_ep0[0] = '\0';
        return;
    }
    const unsigned bses = (unsigned)((s->gotgctl >> 19) & 1u);
    const unsigned ln = (unsigned)((s->dsts >> 22) & 3u);
    snprintf(line_dwc, dwc_sz,
             "USB_DIAG %s dwc: id=0x%08" PRIx32 " hw2=0x%08" PRIx32
             " hw3=0x%08" PRIx32 " hw4=0x%08" PRIx32
             " gdfifo=0x%08" PRIx32 " grx=0x%08" PRIx32 " tx0=0x%08" PRIx32
             " gotg=0x%08" PRIx32 "(bses=%u) gusb=0x%08" PRIx32 " gahb=0x%08" PRIx32
             " gsts=0x%08" PRIx32 " gmsk=0x%08" PRIx32 " dcfg=0x%08" PRIx32
             " dctl=0x%08" PRIx32 " dsts=0x%08" PRIx32 "(ln=%u) pcgc=0x%08" PRIx32,
             label, s->gsnpsid, s->ghwcfg2, s->ghwcfg3, s->ghwcfg4,
             s->gdfifocfg, s->grxfsiz, s->dieptxf0,
             s->gotgctl, bses, s->gusbcfg, s->gahbcfg,
             s->gintsts, s->gintmsk, s->dcfg,
             s->dctl, s->dsts, ln, s->pcgcctl);
    snprintf(line_ep0, ep0_sz,
             "USB_DIAG %s ep0: daint=0x%08" PRIx32 " daintm=0x%08" PRIx32
             " deach=0x%08" PRIx32 " octl=0x%08" PRIx32 " oint=0x%08" PRIx32
             " otsiz=0x%08" PRIx32 " odma=0x%08" PRIx32 " ictl=0x%08" PRIx32
             " iint=0x%08" PRIx32 " itsiz=0x%08" PRIx32 " idma=0x%08" PRIx32,
             label, s->daint, s->daintmsk, s->deachint,
             s->doepctl0, s->doepint0, s->doeptsiz0, s->doepdma0,
             s->diepctl0, s->diepint0, s->dieptsiz0, s->diepdma0);
}

static bool fallback_wait_ms(int ms, bool stop_on_mount) {
    for (int elapsed = 0; elapsed < ms; elapsed += 20) {
        if (atomic_load(&s_hs_fallback_cancel)) return false;
        if (stop_on_mount && tud_mounted()) return true;
        int step = ms - elapsed;
        if (step > 20) step = 20;
        vTaskDelay(pdMS_TO_TICKS(step));
    }
    return !atomic_load(&s_hs_fallback_cancel);
}

static void usb_hs_fallback_task(void *arg) {
    (void)arg;
    if (!fallback_wait_ms(2500, true)) goto out;
    usb_diag_capture(&s_diag_hs_check);
    if (!tud_mounted() && !atomic_load(&s_hs_fallback_cancel) && usb_otghs_regs_accessible()) {
        s_diag_fs_fallback = true;
        tud_disconnect();
        if (!fallback_wait_ms(350, false)) goto out;
        if (!atomic_load(&s_hs_fallback_cancel) && usb_otghs_regs_accessible()) {
            USB_OTGHS.dcfg_reg.devspd = 1; // DCFG_SPEED_FULL_30_60MHZ: UTMI 全速 12Mbps 回退。
            tud_connect();
        }
        if (!fallback_wait_ms(2500, true)) goto out;
        usb_diag_capture(&s_diag_fs_check);
    }
out:
    atomic_store(&s_hs_fallback_running, false);
    vTaskDelete(NULL);
}

static void usb_diag_replay_task(void *arg) {
    (void)arg;
    unsigned gen = atomic_load(&s_diag_gen);
    vTaskDelay(pdMS_TO_TICKS(2000));
    for (int i = 0; i < 60; ++i) {
        if (atomic_load(&s_diag_session_active)) break;
        unsigned cur = atomic_load(&s_diag_gen);
        if (cur != gen) {
            gen = cur;
            i = 0;
        }
        for (size_t k = 0; k < sizeof(s_diag_lines) / sizeof(s_diag_lines[0]); ++k) {
            if (s_diag_lines[k][0]) ESP_LOGI(TAG, "%s", s_diag_lines[k]);
        }
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
    atomic_store(&s_diag_replay_running, false);
    vTaskDelete(NULL);
}

static void usb_diag_replay_start(void) {
    snprintf(s_diag_lines[0], sizeof(s_diag_lines[0]),
             "USB_DIAG summary: stage=%d err=%s(%d) bvalid=%d fs_fb=%d"
             " ev(rst=%u unp=%u susp=%u res=%u setup=%u xfer=%u fn=%u) spd=%u",
             s_diag_start_stage, esp_err_to_name(s_diag_start_err), (int)s_diag_start_err,
             s_diag_bvalid_was_forced ? 1 : 0, s_diag_fs_fallback ? 1 : 0,
             (unsigned)atomic_load(&s_ev_reset), (unsigned)atomic_load(&s_ev_unplug),
             (unsigned)atomic_load(&s_ev_susp), (unsigned)atomic_load(&s_ev_res),
             (unsigned)atomic_load(&s_ev_setup), (unsigned)atomic_load(&s_ev_xfer),
             (unsigned)atomic_load(&s_ev_func), (unsigned)tud_speed_get());
    usb_diag_format_snap(s_diag_lines[1], sizeof(s_diag_lines[1]),
                         s_diag_lines[2], sizeof(s_diag_lines[2]),
                         s_diag_lines[3], sizeof(s_diag_lines[3]),
                         "hs_check", &s_diag_hs_check);
    usb_diag_format_snap(s_diag_lines[4], sizeof(s_diag_lines[4]),
                         s_diag_lines[5], sizeof(s_diag_lines[5]),
                         s_diag_lines[6], sizeof(s_diag_lines[6]),
                         "fs_check", &s_diag_fs_check);
    usb_diag_format_snap(s_diag_lines[7], sizeof(s_diag_lines[7]),
                         s_diag_lines[8], sizeof(s_diag_lines[8]),
                         s_diag_lines[9], sizeof(s_diag_lines[9]),
                         "before_stop", &s_diag_before_stop);
    atomic_fetch_add(&s_diag_gen, 1u);
    if (!atomic_exchange(&s_diag_replay_running, true)) {
        if (xTaskCreate(usb_diag_replay_task, "usb_diag", 3072, NULL, 2, NULL) != pdPASS) {
            atomic_store(&s_diag_replay_running, false);
        }
    }
}
#endif

// 在USB任务内确认已接纳的事件全部退出，再停车；不强删持有SD锁的任务。
// Acknowledge accepted events on the USB task before parking; never kill a task holding SD locks.
static void park_usb_task(void *unused) {
    (void)unused;
    if (atomic_load(&s_usb_stop_state) != USB_DRAINING) {
        atomic_store(&s_usb_park_queued, false);
        // 超时与新请求交错时补发一次，避免丢失排空请求。
        // Requeue a raced retry after clearing the stale callback's ownership.
        if (atomic_load(&s_usb_stop_state) == USB_DRAINING && !atomic_exchange(&s_usb_park_queued, true))
            usbd_defer_func(park_usb_task, NULL, false);
        return;
    }
    if (tud_task_event_ready()) { usbd_defer_func(park_usb_task, NULL, false); return; }
    int expected = USB_DRAINING;
    if (atomic_compare_exchange_strong(&s_usb_stop_state, &expected, USB_PARKED)) {
        atomic_store(&s_usb_park_queued, false);
        vTaskSuspend(NULL);
    } else {
        atomic_store(&s_usb_park_queued, false);
        if (atomic_load(&s_usb_stop_state) == USB_DRAINING && !atomic_exchange(&s_usb_park_queued, true))
            usbd_defer_func(park_usb_task, NULL, false);
    }
}
static esp_err_t quiesce_usb_task(void) {
    if (atomic_load(&s_usb_stop_state) == USB_PARKED) return ESP_OK;
    atomic_store(&s_usb_stop_state, USB_DRAINING);
    tud_disconnect();
    // 旧超时请求可能尚在USB队列；不能另加一个相互排不空的停车回调。
    // A timed-out callback may still be queued; never create mutually requeued parking callbacks.
    if (!atomic_exchange(&s_usb_park_queued, true)) usbd_defer_func(park_usb_task, NULL, false);
    TickType_t start = xTaskGetTickCount();
    while (atomic_load(&s_usb_stop_state) != USB_PARKED) {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(2000)) {
            int expected = USB_DRAINING;
            if (atomic_compare_exchange_strong(&s_usb_stop_state, &expected, USB_RUNNING)) {
                tud_connect();
                s_cleanup_pending = false;
                return ESP_ERR_TIMEOUT;
            }
        }
        vTaskDelay(1);
    }
    return ESP_OK;
}

// S31的USJ/UTMI独立，GPIO36只切物理通路，不做S3共享PHY切换。
// S31 USJ/UTMI are separate; GPIO36 switches the board route, not an S3 shared PHY.
static esp_err_t restore_serial_phy(void) { return metalio_usb_route_serial(true); }
static esp_err_t release_serial_phy(void) { return metalio_usb_route_serial(false); }

bool usb_storage_active(void) { return s_active; }
bool usb_storage_connected(void) { return s_active && !s_cleanup_pending && tud_mounted(); }

void usb_storage_phy_init(void) {
    metalio_usb_serial_startup();
}

static void restore_local(void) {
    esp_err_t err = read_pico_sd_remount();
    if (err != ESP_OK && err != ESP_ERR_NOT_FINISHED) ESP_LOGW(TAG, "SD remount: %s", esp_err_to_name(err));
}

esp_err_t usb_storage_start(void) {
    book_lock_collage_invalidate();
    if (!(book_cover_jobs_quiesce(2000) && ui_avatar_quiesce(2000))) return ESP_ERR_NOT_FINISHED;
    if (s_cleanup_pending) return ESP_ERR_INVALID_STATE;
    if (s_active) return ESP_OK;
    read_pico_sd_info_t info = {0};
    if (read_pico_sd_get_info(&info) != ESP_OK || !info.mounted) return ESP_ERR_INVALID_STATE;
    // 字体文件在 SD 上，先关闭句柄再卸载。/ Close the SD-backed font before unmounting.
    if (!ttf_font_is_builtin()) ttf_font_open_builtin();
#ifdef ESP_PLATFORM
    memset(&s_diag_hs_check, 0, sizeof(s_diag_hs_check));
    memset(&s_diag_fs_check, 0, sizeof(s_diag_fs_check));
    memset(&s_diag_before_stop, 0, sizeof(s_diag_before_stop));
    s_diag_start_stage = 0;
    s_diag_start_err = ESP_OK;
    s_diag_bvalid_forced = false;
    s_diag_bvalid_was_forced = false;
    s_diag_fs_fallback = false;
    atomic_store(&s_ev_reset, 0u);
    atomic_store(&s_ev_unplug, 0u);
    atomic_store(&s_ev_susp, 0u);
    atomic_store(&s_ev_res, 0u);
    atomic_store(&s_ev_setup, 0u);
    atomic_store(&s_ev_xfer, 0u);
    atomic_store(&s_ev_func, 0u);
#endif
    esp_err_t err = read_pico_sd_usb_acquire(&s_card);
    if (err != ESP_OK) {
        read_pico_sd_info_t retained={0};
        (void)read_pico_sd_get_info(&retained);
        if(retained.mounted)return err;
        goto fail;
    }
#ifdef ESP_PLATFORM
    s_diag_start_stage = 1;
#endif
    // 电脑弹出磁盘时不可让 MSC 驱动自动挂载 /data；本机只通过 read_pico_sd 恢复 /sdcard。
    // Never auto-mount /data on host eject; only read_pico_sd may restore /sdcard.
    tinyusb_msc_driver_config_t msc = {.user_flags.auto_mount_off = 1};
    err = tinyusb_msc_install_driver(&msc);
    if (err != ESP_OK) goto fail;
    s_msc_ready = true;
#ifdef ESP_PLATFORM
    s_diag_start_stage = 2;
#endif
    tinyusb_msc_storage_config_t storage = {
        .medium.card = s_card,
        .mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB,
        .fat_fs = { .do_not_format = true, .config.max_files = 4 },
    };
    err = tinyusb_msc_new_storage_sdmmc(&storage, &s_storage);
    if (err != ESP_OK) goto fail;
#ifdef ESP_PLATFORM
    s_diag_start_stage = 3;
    atomic_store(&s_diag_session_active, true);
#endif
    tinyusb_config_t usb = TINYUSB_DEFAULT_CONFIG();
    err = release_serial_phy();
    if (err != ESP_OK) goto fail;
#ifdef ESP_PLATFORM
    s_diag_start_stage = 4;
#endif
    // 给主机留出明确的 500ms 断开窗口再接入高速 UTMI，与 metalio_usb.c 保持一致。
    vTaskDelay(pdMS_TO_TICKS(500));
    err = tinyusb_driver_install(&usb);
    if (err != ESP_OK) goto fail;
    s_usb_ready = true;
#ifdef ESP_PLATFORM
    s_diag_start_stage = 5;
    if (usb_otghs_regs_accessible() && !USB_OTGHS.gotgctl_reg.bsesvld) {
        vTaskDelay(pdMS_TO_TICKS(30));
        if (!USB_OTGHS.gotgctl_reg.bsesvld) {
            s_diag_bvalid_forced = true;
            s_diag_bvalid_was_forced = true;
            USB_OTGHS.gotgctl_reg.bvalidoven = 1;
            USB_OTGHS.gotgctl_reg.bvalidovval = 1;
            tud_disconnect();
            vTaskDelay(pdMS_TO_TICKS(50));
            tud_connect();
        }
    }
#endif
    s_active = true;
#ifdef ESP_PLATFORM
    s_diag_start_stage = 6;
    atomic_store(&s_hs_fallback_cancel, false);
    if (!atomic_exchange(&s_hs_fallback_running, true)) {
        if (xTaskCreate(usb_hs_fallback_task, "usb_hsfb", 3072, NULL, 2, NULL) != pdPASS) {
            atomic_store(&s_hs_fallback_running, false);
        }
    }
#endif
    ESP_LOGI(TAG, "TF card exposed as USB MSC");
    return ESP_OK;
fail:
#ifdef ESP_PLATFORM
    s_diag_start_err = err;
    usb_diag_capture(&s_diag_before_stop);
#endif
    ESP_LOGE(TAG, "USB start failed: %s", esp_err_to_name(err));
    // 启动失败也走同一个收尾路径，失败的存储句柄必须保留供重试。
    // Failed starts use the same teardown; retain any storage handle that still needs cleanup.
    s_active = true;
    (void)usb_storage_stop();
    return err;
}

esp_err_t usb_storage_stop(void) {
    if (!s_active && !s_storage && !s_usb_ready && !s_msc_ready) {
        return restore_serial_phy();
    }
    s_cleanup_pending = true;
    esp_err_t err = ESP_OK;
    esp_err_t route_err;
    // 先排空并拆USB任务，再删除MSC对象；失败保留卡、对象与清理状态供重试。
    // Drain and remove the USB task before MSC objects; retain card/handles on failure for retry.
    if (s_usb_ready) {
#ifdef ESP_PLATFORM
        atomic_store(&s_hs_fallback_cancel, true);
        for (int waited = 0; waited < 500 && atomic_load(&s_hs_fallback_running); waited += 10) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        usb_diag_capture(&s_diag_before_stop);
        if (s_diag_bvalid_forced && usb_otghs_regs_accessible()) {
            USB_OTGHS.gotgctl_reg.bvalidovval = 0;
            USB_OTGHS.gotgctl_reg.bvalidoven = 0;
            s_diag_bvalid_forced = false;
        }
#endif
        err = quiesce_usb_task();
        if (err != ESP_OK) return err;
        err = tinyusb_driver_uninstall();
        if (err != ESP_OK) goto cleanup;
        s_usb_ready = false;
        atomic_store(&s_usb_stop_state, USB_RUNNING);
        atomic_store(&s_usb_park_queued, false);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    for (int attempt = 0; s_storage && attempt < 20; ++attempt) {
        err = tinyusb_msc_delete_storage(s_storage);
        if (err == ESP_OK) { s_storage = NULL; break; }
        if (err != ESP_ERR_INVALID_STATE) goto cleanup;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_storage) goto cleanup;
    if (s_msc_ready) {
        err = tinyusb_msc_uninstall_driver();
        if (err != ESP_OK) goto cleanup;
        s_msc_ready = false;
    }

cleanup:
    // 所有退出路径都尝试归还串口；只有 USB/MSC 完全退出后才释放卡和恢复本机挂载。
    // Reclaim the console on every exit; free the card and remount only after USB/MSC fully stop.
    route_err = restore_serial_phy();
#ifdef ESP_PLATFORM
    if (route_err == ESP_OK &&
        (s_diag_hs_check.valid || s_diag_fs_check.valid || s_diag_before_stop.valid || s_diag_start_err != ESP_OK)) {
        atomic_store(&s_diag_session_active, false);
        usb_diag_replay_start();
    }
#endif
    if (s_storage || s_usb_ready || s_msc_ready) {
        // 暂停主循环的卡访问与自动休眠，保留句柄供“结束 USB 读卡”再次收尾。
        // Keep card access and idle sleep paused until End USB retries the retained handles.
        s_active = true;
        return err == ESP_OK ? ESP_ERR_INVALID_STATE : err;
    }
    if (route_err != ESP_OK) return route_err;
    // 原始卡/DMA由统一驱动回收；失败继续保留清理状态。/ Unified driver reclaims raw card/DMA; failures retain cleanup state.
    err=read_pico_sd_usb_release();
    if(err!=ESP_OK)return err;
    s_card=NULL;
    s_active = false;
    s_cleanup_pending = false;
    restore_local();
    return ESP_OK;
}
