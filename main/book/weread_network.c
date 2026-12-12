// STA lifecycle belongs to the UI task. The worker only reads the published state.
#include "weread.h"
#include "read_pico_transfer.h"
#include "usb_storage.h"
#include "ttf_font.h"
#include "esp_timer.h"
#include <stdatomic.h>

static _Atomic wr_network_t state;
static atomic_uint generation;
static int64_t deadline, retry_at;
static bool started_here;

bool wr_online(void) {
    read_pico_transfer_status_t status;
    read_pico_transfer_get_status(&status);
    return status.network_ready && status.mode == READ_PICO_TRANSFER_MODE_STA;
}

wr_network_t wr_network_state(void) { return atomic_load(&state); }
unsigned wr_network_generation(void) { return atomic_load(&generation); }

static wr_network_t publish(wr_network_t next) {
    if (next != WR_NET_ONLINE && state == WR_NET_ONLINE) ++generation;
    state = next;
    return next;
}

static wr_network_t connect_sta(bool recovery) {
    read_pico_transfer_status_t status;
    read_pico_transfer_get_status(&status);
    if (usb_storage_active() || status.state == READ_PICO_TRANSFER_UPLOADING ||
        (status.state != READ_PICO_TRANSFER_STOPPED && status.mode != READ_PICO_TRANSFER_MODE_STA))
        return publish(WR_NET_IN_USE);
    if (status.network_ready && status.mode == READ_PICO_TRANSFER_MODE_STA) return publish(WR_NET_ONLINE);
    if (status.state == READ_PICO_TRANSFER_STARTING)
        return publish(recovery ? WR_NET_RECONNECTING : WR_NET_CONNECTING);
    char ssid[33];
    bool configured = false;
    if (read_pico_transfer_get_saved_wifi(ssid, &configured) != ESP_OK)
        return publish(WR_NET_FAILED);
    if (!configured) return publish(WR_NET_NEED_SETUP);
    if (status.state != READ_PICO_TRANSFER_STOPPED &&
        (!status.network_only || !read_pico_transfer_try_stop_if_idle()))
        return publish(WR_NET_IN_USE);
    const read_pico_transfer_cfg_t cfg = {.mode=READ_PICO_TRANSFER_MODE_STA, .network_only=true};
    ttf_font_cache_clear_all();
    if (read_pico_transfer_start(&cfg) != ESP_OK) return publish(WR_NET_FAILED);
    started_here = true;
    return publish(recovery ? WR_NET_RECONNECTING : WR_NET_CONNECTING);
}

wr_network_t wr_network_ensure(void) {
    if (state == WR_NET_CONNECTING || state == WR_NET_RECONNECTING) {
        wr_network_tick();
        if (state == WR_NET_CONNECTING || state == WR_NET_RECONNECTING) return state;
    }
    deadline = esp_timer_get_time() + 30000000;
    if (state != WR_NET_ONLINE) started_here = false;
    return connect_sta(false);
}

void wr_network_cancel(void) {
    if (started_here) {
        read_pico_transfer_status_t status;
        read_pico_transfer_get_status(&status);
        if (status.network_only && !status.network_ready &&
            (status.state == READ_PICO_TRANSFER_STARTING || status.state == READ_PICO_TRANSFER_ERROR))
            (void)read_pico_transfer_try_stop_if_idle();
    }
    started_here = false;
    publish(wr_online() ? WR_NET_ONLINE : WR_NET_OFFLINE);
}

void wr_network_tick(void) {
    wr_network_t current = state;
    if (current == WR_NET_OFFLINE || current == WR_NET_NEED_SETUP ||
        current == WR_NET_FAILED || current == WR_NET_IN_USE) return;
    if (current != WR_NET_CONNECTING && !wr_busy()) {
        if (current == WR_NET_RECONNECTING) wr_network_cancel();
        return;
    }
    read_pico_transfer_status_t status;
    read_pico_transfer_get_status(&status);
    if (status.mode == READ_PICO_TRANSFER_MODE_STA && status.network_ready) {
        publish(WR_NET_ONLINE);
        return;
    }
    // STOPPED includes an explicit user disconnect. Never undo it.
    if (status.state == READ_PICO_TRANSFER_STOPPED || status.mode != READ_PICO_TRANSFER_MODE_STA ||
        status.state == READ_PICO_TRANSFER_UPLOADING) {
        publish(WR_NET_OFFLINE);
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (current == WR_NET_ONLINE) {
        deadline = now + 60000000;
        retry_at = now + 1000000;
        current = publish(WR_NET_RECONNECTING);
    }
    if (now >= deadline || (current == WR_NET_CONNECTING && status.state == READ_PICO_TRANSFER_ERROR)) {
        wr_network_cancel();
        publish(WR_NET_FAILED);
    } else if (status.state == READ_PICO_TRANSFER_ERROR && now >= retry_at) {
        retry_at = now + 3000000;
        connect_sta(true);
    }
}
