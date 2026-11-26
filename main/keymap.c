#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs.h"

#include "keymap.h"

static const char *TAG = "keymap";

typedef struct {
    uint8_t type;
    uint8_t arg;
    uint8_t arg2;
} action_t;

typedef struct {
    uint8_t code;
    uint8_t tap_key;
    uint8_t hold_type;
    uint8_t hold_arg;
    bool armed;
    bool held;
    esp_timer_handle_t timer;
} pending_t;

static action_t s_map[KEYMAP_LAYERS][256];
static uint16_t s_tap_ms = 200;
static uint8_t s_base = 0;
static uint8_t s_toggle = 0;
static uint8_t s_moment[KEYMAP_LAYERS];
static uint8_t s_mod_count[8];
static uint8_t s_locked_mods = 0;
static uint8_t s_down_type[256];
static uint8_t s_down_arg[256];
static uint8_t s_down_mod[256];
static struct {
    uint8_t phys;
    uint8_t out;
} s_keys[12];
static int s_nkeys;
static uint8_t s_prev_mods;
static uint8_t s_prev_keys[6];
static bool s_have_prev;
static pending_t s_pending[6];
static uint8_t s_pulse;
static uint8_t s_pulse_mods;
static uint8_t s_after;
static uint8_t s_dead = 0xff;
static uint8_t s_dead_phys;
static uint8_t s_host = 2;
static uint8_t s_solo;
typedef struct {
    uint8_t n;
    uint8_t mod[KEYMAP_MACRO_STEPS];
    uint8_t key[KEYMAP_MACRO_STEPS];
} macro_t;
static macro_t s_macros[KEYMAP_MACROS];
static uint8_t s_seq_mod[KEYMAP_MACRO_STEPS];
static uint8_t s_seq_key[KEYMAP_MACRO_STEPS];
static uint8_t s_seq_n;
static uint8_t s_seq_i;
static uint8_t s_seq_up;
static uint32_t s_pulse_epoch;
static bool s_stopping[6];
static TaskHandle_t s_pulse_task;
static keymap_emit_fn s_emit;
static SemaphoreHandle_t s_lock;
static uint8_t s_last;
static esp_timer_handle_t s_stop_timers[8];
static int s_nstop;

static bool layer_on(int layer)
{
    if (layer == s_base) {
        return true;
    }
    if (layer < s_base) {
        return false;
    }
    return s_moment[layer] > 0 || (s_toggle & (1u << layer)) != 0;
}

static action_t lookup(uint8_t code)
{
    for (int layer = KEYMAP_LAYERS - 1; layer >= 0; layer--) {
        if (!layer_on(layer)) {
            continue;
        }
        if (s_map[layer][code].type != ACT_TRANS) {
            return s_map[layer][code];
        }
    }
    action_t id = {.type = ACT_KEY, .arg = code, .arg2 = 0};
    return id;
}

static uint8_t mods_now(void)
{
    uint8_t mods = s_locked_mods;
    for (int i = 0; i < 8; i++) {
        if (s_mod_count[i]) {
            mods |= (uint8_t)(1u << i);
        }
    }
    return mods;
}

static void add_mod(uint8_t mask)
{
    for (int i = 0; i < 8; i++) {
        if (mask & (1u << i)) {
            s_mod_count[i]++;
        }
    }
}

static void sub_mod(uint8_t mask)
{
    for (int i = 0; i < 8; i++) {
        if ((mask & (1u << i)) && s_mod_count[i]) {
            s_mod_count[i]--;
        }
    }
}

static void add_key(uint8_t phys, uint8_t out)
{
    for (int i = 0; i < s_nkeys; i++) {
        if (s_keys[i].phys == phys) {
            s_keys[i].out = out;
            return;
        }
    }
    if (s_nkeys < (int)(sizeof(s_keys) / sizeof(s_keys[0]))) {
        s_keys[s_nkeys].phys = phys;
        s_keys[s_nkeys].out = out;
        s_nkeys++;
    }
}

static void remove_key(uint8_t phys)
{
    for (int i = 0; i < s_nkeys; i++) {
        if (s_keys[i].phys == phys) {
            s_keys[i] = s_keys[s_nkeys - 1];
            s_nkeys--;
            return;
        }
    }
}

static void rebuild(void)
{
    uint8_t report[8] = {0};
    uint8_t mods = (s_after || s_solo) ? 0 : mods_now();
    uint8_t keys[6] = {0};
    int n = 0;

    mods |= s_pulse_mods;
    if (s_pulse >= 0xE0) {
        mods |= (uint8_t)(1u << (s_pulse - 0xE0));
    } else if (s_pulse && n < 6) {
        keys[n++] = s_pulse;
    }
    if (s_after || s_solo) {
        report[0] = mods;
        memcpy(&report[2], keys, 6);
        if (s_emit) {
            s_emit(report);
        }
        return;
    }
    for (int i = 0; i < s_nkeys && n < 6; i++) {
        uint8_t out = s_keys[i].out;
        if (out >= 0xE0 && out <= 0xE7) {
            mods |= (uint8_t)(1u << (out - 0xE0));
        } else if (out) {
            keys[n++] = out;
        }
    }
    report[0] = mods;
    memcpy(&report[2], keys, 6);
    if (s_emit) {
        s_emit(report);
    }
}

static void schedule_pulse(uint8_t mods, uint8_t key)
{
    s_pulse_mods = mods;
    s_pulse = key;
    s_pulse_epoch++;
    rebuild();
    if (s_pulse_task) {
        xTaskNotifyGive(s_pulse_task);
    }
}

/* Accent order: acute, grave, diaeresis, circumflex, tilde.
 * Each pair is the modifier byte and HID code the computer layout treats as that dead key. */
static bool dead_hid(uint8_t accent, uint8_t *mod, uint8_t *key)
{
    static const uint8_t table[4][5][2] = {
        {{0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0}},
        {{0x00, 0x34}, {0x00, 0x35}, {0x02, 0x34}, {0x02, 0x23}, {0x02, 0x35}},
        {{0x00, 0x2E}, {0x02, 0x2E}, {0x00, 0x30}, {0x02, 0x30}, {0x40, 0x30}},
        {{0x00, 0x2E}, {0x02, 0x2E}, {0x40, 0x2F}, {0x00, 0x35}, {0x40, 0x30}},
    };
    if (s_host > 3 || accent > 4) {
        return false;
    }
    *mod = table[s_host][accent][0];
    *key = table[s_host][accent][1];
    return *key != 0;
}

static void apply_hold(pending_t *p)
{
    p->held = true;
    s_down_type[p->code] = p->hold_type;
    s_down_arg[p->code] = p->hold_arg;
    if (p->hold_type == ACT_LAYER_HOLD && p->hold_arg < KEYMAP_LAYERS) {
        s_moment[p->hold_arg]++;
    } else if (p->hold_type == ACT_MOD_HOLD) {
        add_mod(p->hold_arg);
    }
}

static bool resolve_pending_holds(void)
{
    bool any = false;
    for (int i = 0; i < 6; i++) {
        if (!s_pending[i].armed) {
            continue;
        }
        s_pending[i].armed = false;
        s_stopping[i] = true;
        if (s_nstop < 8) {
            s_stop_timers[s_nstop++] = s_pending[i].timer;
        }
        apply_hold(&s_pending[i]);
        any = true;
    }
    return any;
}

static void tap_timer_cb(void *arg)
{
    int idx = (int)(intptr_t)arg;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_pending[idx].armed) {
        s_pending[idx].armed = false;
        apply_hold(&s_pending[idx]);
        rebuild();
    }
    xSemaphoreGive(s_lock);
}

static int alloc_pending(void)
{
    for (int i = 0; i < 6; i++) {
        if (!s_pending[i].armed && !s_pending[i].held && !s_stopping[i]) {
            return i;
        }
    }
    return -1;
}

static void on_down(uint8_t code)
{
    if (!code || s_down_type[code] || code == 0) {
        return;
    }
    for (int i = 0; i < 6; i++) {
        if (s_pending[i].armed && s_pending[i].code == code) {
            return;
        }
    }
    s_last = code;
    if (resolve_pending_holds()) {
        rebuild();
    }

    action_t a = lookup(code);
    if (s_dead != 0xff && code != s_dead_phys && a.type != ACT_DEAD &&
        a.type != ACT_MOD_HOLD && a.type != ACT_MOD_TOGGLE &&
        !(code >= 0xE0 && code <= 0xE7)) {
        uint8_t accent = s_dead;
        uint8_t mod = 0;
        uint8_t key = 0;
        s_dead = 0xff;
        if (code != 41 && code != 42 && dead_hid(accent, &mod, &key)) {
            s_after = code;
            schedule_pulse(mod, key);
            return;
        }
    }
    if (a.type == ACT_TRANS) {
        a.type = ACT_KEY;
        a.arg = code;
    }
    if (a.type == ACT_NONE) {
        s_down_type[code] = ACT_NONE;
        return;
    }
    if (a.type == ACT_TAP_LAYER || a.type == ACT_TAP_MOD) {
        int slot = alloc_pending();
        if (slot < 0) {
            return;
        }
        pending_t *p = &s_pending[slot];
        p->code = code;
        p->tap_key = a.arg2;
        p->hold_arg = a.arg;
        p->hold_type = (a.type == ACT_TAP_LAYER) ? ACT_LAYER_HOLD : ACT_MOD_HOLD;
        p->armed = true;
        p->held = false;
        esp_timer_start_once(p->timer, (uint64_t)s_tap_ms * 1000ULL);
        return;
    }

    s_down_type[code] = a.type;
    s_down_arg[code] = a.arg;
    switch (a.type) {
    case ACT_KEY:
        s_down_mod[code] = a.arg2;
        if (a.arg2) {
            add_mod(a.arg2);
        }
        add_key(code, a.arg);
        break;
    case ACT_MACRO:
        if (a.arg < KEYMAP_MACROS && s_macros[a.arg].n > 0 && s_macros[a.arg].n <= KEYMAP_MACRO_STEPS) {
            macro_t *m = &s_macros[a.arg];
            s_seq_n = m->n;
            s_seq_i = 0;
            s_seq_up = 0;
            memcpy(s_seq_mod, m->mod, m->n);
            memcpy(s_seq_key, m->key, m->n);
            s_solo = 1;
            schedule_pulse(m->mod[0], m->key[0]);
        }
        break;
    case ACT_MOD_HOLD:
        add_mod(a.arg);
        break;
    case ACT_MOD_TOGGLE:
        s_locked_mods ^= a.arg;
        break;
    case ACT_LAYER_HOLD:
        if (a.arg < KEYMAP_LAYERS) {
            s_moment[a.arg]++;
        }
        break;
    case ACT_LAYER_TOGGLE:
        if (a.arg < KEYMAP_LAYERS && a.arg != s_base) {
            s_toggle ^= (uint8_t)(1u << a.arg);
        }
        break;
    case ACT_LAYER_GOTO:
        if (a.arg < KEYMAP_LAYERS) {
            s_base = a.arg;
            s_toggle = 0;
            memset(s_moment, 0, sizeof(s_moment));
        }
        break;
    case ACT_DEAD:
        if (a.arg <= 4) {
            s_dead = a.arg;
            s_dead_phys = code;
        }
        break;
    default:
        break;
    }
    rebuild();
}

static void on_up(uint8_t code)
{
    if (!code) {
        return;
    }
    for (int i = 0; i < 6; i++) {
        if (s_pending[i].code == code && s_pending[i].armed) {
            s_pending[i].armed = false;
            s_stopping[i] = true;
            if (s_nstop < 8) {
                s_stop_timers[s_nstop++] = s_pending[i].timer;
            }
            if (s_pending[i].tap_key) {
                schedule_pulse(0, s_pending[i].tap_key);
            }
            return;
        }
        if (s_pending[i].code == code && s_pending[i].held) {
            s_pending[i].held = false;
        }
    }

    uint8_t type = s_down_type[code];
    uint8_t arg = s_down_arg[code];
    uint8_t held_mod = s_down_mod[code];
    s_down_type[code] = 0;
    s_down_arg[code] = 0;
    s_down_mod[code] = 0;
    switch (type) {
    case ACT_KEY:
        remove_key(code);
        if (held_mod) {
            sub_mod(held_mod);
        }
        break;
    case ACT_MOD_HOLD:
        sub_mod(arg);
        break;
    case ACT_LAYER_HOLD:
        if (arg < KEYMAP_LAYERS && s_moment[arg]) {
            s_moment[arg]--;
        }
        break;
    default:
        break;
    }
    if (type) {
        rebuild();
    }
}

static bool in_list(const uint8_t *keys, uint8_t code)
{
    if (!code) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (keys[i] == code) {
            return true;
        }
    }
    return false;
}

static void pulse_task(void *arg)
{
    uint32_t seen = 0;
    (void)arg;
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            uint32_t mine = s_pulse_epoch;
            xSemaphoreGive(s_lock);
            if (mine == seen) {
                break;
            }
            seen = mine;
            vTaskDelay(pdMS_TO_TICKS(20));
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_pulse_epoch == seen && s_seq_n) {
                if (!s_seq_up) {
                    s_pulse = 0;
                    s_pulse_mods = 0;
                    s_seq_up = 1;
                    rebuild();
                    s_pulse_epoch++;
                    if (s_pulse_task) {
                        xTaskNotifyGive(s_pulse_task);
                    }
                } else {
                    s_seq_i++;
                    s_seq_up = 0;
                    if (s_seq_i < s_seq_n) {
                        schedule_pulse(s_seq_mod[s_seq_i], s_seq_key[s_seq_i]);
                    } else {
                        s_seq_n = 0;
                        s_solo = 0;
                        s_pulse = 0;
                        s_pulse_mods = 0;
                        rebuild();
                    }
                }
            } else if (s_pulse_epoch == seen) {
                uint8_t follow = s_after;
                s_after = 0;
                s_pulse = 0;
                s_pulse_mods = 0;
                if (follow && (in_list(s_prev_keys, follow) ||
                               (follow >= 0xE0 && follow <= 0xE7 &&
                                (s_prev_mods & (1u << (follow - 0xE0)))))) {
                    on_down(follow);
                } else if (follow) {
                    action_t out = lookup(follow);
                    uint8_t key = follow;
                    uint8_t tap_mod = 0;
                    if (out.type == ACT_KEY) {
                        key = out.arg;
                        tap_mod = out.arg2;
                    } else if (out.type == ACT_NONE || out.type == ACT_DEAD || out.type == ACT_MACRO) {
                        key = 0;
                    }
                    if (key) {
                        schedule_pulse(tap_mod, key);
                    } else {
                        rebuild();
                    }
                } else {
                    rebuild();
                }
            }
            xSemaphoreGive(s_lock);
        }
    }
}

/* The whole map is 6 KB or more, and rewriting a blob that size needs a second
 * copy in the 16 KB settings partition. That write failed, so the page kept
 * the edit in RAM and a reboot loaded the old (or empty) map. Store only
 * keys that are not plain pass-through, a few hundred bytes. */
typedef struct {
    uint8_t layer;
    uint8_t code;
    uint8_t type;
    uint8_t arg;
    uint8_t arg2;
} saved_key_t;

static void apply_saved(uint8_t layer, uint8_t code, uint8_t type, uint8_t arg, uint8_t arg2)
{
    if (layer >= KEYMAP_LAYERS) {
        return;
    }
    s_map[layer][code].type = type;
    s_map[layer][code].arg = arg;
    s_map[layer][code].arg2 = arg2;
}

static void erase_key_ok(nvs_handle_t h, const char *key)
{
    esp_err_t err = nvs_erase_key(h, key);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "could not drop %s: %s", key, esp_err_to_name(err));
    }
}

static bool save_nvs(void)
{
    int n = 0;
    for (int layer = 0; layer < KEYMAP_LAYERS; layer++) {
        for (int code = 0; code < 256; code++) {
            if (s_map[layer][code].type) {
                n++;
            }
        }
    }
    saved_key_t *list = NULL;
    if (n) {
        list = calloc((size_t)n, sizeof(saved_key_t));
        if (!list) {
            ESP_LOGE(TAG, "keymap store ran out of memory");
            return false;
        }
        int i = 0;
        for (int layer = 0; layer < KEYMAP_LAYERS; layer++) {
            for (int code = 0; code < 256; code++) {
                if (!s_map[layer][code].type) {
                    continue;
                }
                list[i].layer = (uint8_t)layer;
                list[i].code = (uint8_t)code;
                list[i].type = s_map[layer][code].type;
                list[i].arg = s_map[layer][code].arg;
                list[i].arg2 = s_map[layer][code].arg2;
                i++;
            }
        }
    }

    nvs_handle_t h;
    if (nvs_open("keymap", NVS_READWRITE, &h) != ESP_OK) {
        free(list);
        ESP_LOGE(TAG, "keymap store did not open");
        return false;
    }
    /* Drop the old full-map blob first so the small record has room. */
    erase_key_ok(h, "map");
    for (int part = 0; part < 4; part++) {
        char key[3] = {'k', (char)('0' + part), 0};
        erase_key_ok(h, key);
    }
    esp_err_t err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) {
        free(list);
        ESP_LOGE(TAG, "keymap clear failed: %s", esp_err_to_name(err));
        return false;
    }

    if (nvs_open("keymap", NVS_READWRITE, &h) != ESP_OK) {
        free(list);
        ESP_LOGE(TAG, "keymap store did not open");
        return false;
    }
    bool ok = true;
    int at = 0;
    int part = 0;
    while (at < n && part < 4) {
        int take = n - at;
        if (take > 500) {
            take = 500;
        }
        size_t bytes = 2 + (size_t)take * 5;
        uint8_t *buf = malloc(bytes);
        if (!buf) {
            ok = false;
            break;
        }
        buf[0] = (uint8_t)(take & 0xff);
        buf[1] = (uint8_t)((take >> 8) & 0xff);
        for (int i = 0; i < take; i++) {
            uint8_t *p = buf + 2 + i * 5;
            p[0] = list[at + i].layer;
            p[1] = list[at + i].code;
            p[2] = list[at + i].type;
            p[3] = list[at + i].arg;
            p[4] = list[at + i].arg2;
        }
        char key[3] = {'k', (char)('0' + part), 0};
        err = nvs_set_blob(h, key, buf, bytes);
        free(buf);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "keymap store failed: %s", esp_err_to_name(err));
            ok = false;
            break;
        }
        at += take;
        part++;
    }
    if (at < n) {
        ok = false;
    }
    free(list);
    if (nvs_set_u16(h, "tap", s_tap_ms) != ESP_OK || nvs_set_u8(h, "host", s_host) != ESP_OK ||
        nvs_set_blob(h, "mac", s_macros, sizeof(s_macros)) != ESP_OK || nvs_commit(h) != ESP_OK) {
        ok = false;
    }
    nvs_close(h);
    if (ok) {
        ESP_LOGI(TAG, "stored %d keys", n);
    } else {
        ESP_LOGE(TAG, "keymap was not stored");
    }
    return ok;
}

static void load_legacy_map(nvs_handle_t h)
{
    size_t sz = 0;
    if (nvs_get_blob(h, "map", NULL, &sz) != ESP_OK || sz == 0 || sz > 8192) {
        return;
    }
    int layers = 0;
    int stride = 0;
    if (sz == 4u * 256 * 3) {
        layers = 4;
        stride = 3;
    } else if (sz == 8u * 256 * 3) {
        layers = 8;
        stride = 3;
    } else if (sz == 4u * 256 * 4) {
        layers = 4;
        stride = 4;
    } else if (sz == 8u * 256 * 4) {
        layers = 8;
        stride = 4;
    } else {
        ESP_LOGW(TAG, "saved map is %u bytes and was left unused", (unsigned)sz);
        return;
    }
    uint8_t *raw = malloc(sz);
    if (!raw) {
        return;
    }
    size_t got = sz;
    if (nvs_get_blob(h, "map", raw, &got) == ESP_OK && got == sz) {
        for (int layer = 0; layer < layers; layer++) {
            for (int code = 0; code < 256; code++) {
                const uint8_t *p = raw + ((size_t)layer * 256 + code) * stride;
                apply_saved((uint8_t)layer, (uint8_t)code, p[0], p[1], p[2]);
            }
        }
        ESP_LOGI(TAG, "loaded the older layout (%u bytes)", (unsigned)sz);
    }
    free(raw);
}

static bool load_sparse(nvs_handle_t h)
{
    bool any = false;
    for (int part = 0; part < 4; part++) {
        char key[3] = {'k', (char)('0' + part), 0};
        size_t sz = 0;
        esp_err_t err = nvs_get_blob(h, key, NULL, &sz);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            break;
        }
        if (err != ESP_OK || sz < 2 || (sz - 2) % 5 != 0) {
            ESP_LOGW(TAG, "saved keys %s were skipped", key);
            break;
        }
        uint8_t *raw = malloc(sz);
        if (!raw) {
            break;
        }
        size_t got = sz;
        if (nvs_get_blob(h, key, raw, &got) == ESP_OK && got == sz) {
            int count = raw[0] | (raw[1] << 8);
            if ((size_t)(2 + count * 5) == sz) {
                for (int i = 0; i < count; i++) {
                    const uint8_t *p = raw + 2 + i * 5;
                    apply_saved(p[0], p[1], p[2], p[3], p[4]);
                }
                any = true;
            }
        }
        free(raw);
    }
    return any;
}

static void load_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open("keymap", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    if (!load_sparse(h)) {
        load_legacy_map(h);
    }
    uint16_t tap = 200;
    if (nvs_get_u16(h, "tap", &tap) == ESP_OK && tap >= 50 && tap <= 1000) {
        s_tap_ms = tap;
    }
    uint8_t host = 0;
    if (nvs_get_u8(h, "host", &host) == ESP_OK && host <= 3) {
        s_host = host;
    }
    size_t msz = sizeof(s_macros);
    if (nvs_get_blob(h, "mac", s_macros, &msz) != ESP_OK || msz != sizeof(s_macros)) {
        memset(s_macros, 0, sizeof(s_macros));
    }
    nvs_close(h);
}

void keymap_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    memset(s_map, 0, sizeof(s_map));
    load_nvs();
    for (int i = 0; i < 6; i++) {
        const esp_timer_create_args_t args = {
            .callback = tap_timer_cb,
            .arg = (void *)(intptr_t)i,
            .name = "tap",
        };
        esp_timer_create(&args, &s_pending[i].timer);
    }
    s_have_prev = true;
    xTaskCreate(pulse_task, "kbd_pulse", 3072, NULL, 5, &s_pulse_task);
    ESP_LOGI(TAG, "tap-hold %u ms", s_tap_ms);
}

void keymap_set_emit(keymap_emit_fn fn)
{
    s_emit = fn;
}

void keymap_on_report(const uint8_t report[8])
{
    uint8_t mods = report[0];
    uint8_t keys[6];
    memcpy(keys, &report[2], 6);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_nstop = 0;
    if (s_have_prev) {
        for (int b = 0; b < 8; b++) {
            uint8_t code = (uint8_t)(0xE0 + b);
            bool was = s_prev_mods & (1u << b);
            bool now = mods & (1u << b);
            if (was && !now) {
                on_up(code);
            }
        }
        for (int i = 0; i < 6; i++) {
            if (s_prev_keys[i] && !in_list(keys, s_prev_keys[i])) {
                on_up(s_prev_keys[i]);
            }
        }
        for (int b = 0; b < 8; b++) {
            uint8_t code = (uint8_t)(0xE0 + b);
            bool was = s_prev_mods & (1u << b);
            bool now = mods & (1u << b);
            if (!was && now) {
                on_down(code);
            }
        }
        for (int i = 0; i < 6; i++) {
            if (keys[i] && !in_list(s_prev_keys, keys[i]) && lookup(keys[i]).type == ACT_DEAD) {
                on_down(keys[i]);
            }
        }
        for (int i = 0; i < 6; i++) {
            if (keys[i] && !in_list(s_prev_keys, keys[i]) && lookup(keys[i]).type != ACT_DEAD) {
                on_down(keys[i]);
            }
        }
    }
    s_prev_mods = mods;
    memcpy(s_prev_keys, keys, 6);
    s_have_prev = true;
    esp_timer_handle_t stop[8];
    int nstop = s_nstop;
    memcpy(stop, s_stop_timers, sizeof(stop));
    xSemaphoreGive(s_lock);
    for (int i = 0; i < nstop; i++) {
        if (stop[i]) {
            esp_timer_stop(stop[i]);
        }
    }
    if (nstop) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < 6; i++) {
            if (s_stopping[i] && !s_pending[i].armed) {
                s_stopping[i] = false;
            }
        }
        xSemaphoreGive(s_lock);
    }
}

bool keymap_set(int layer, int code, uint8_t type, uint8_t arg, uint8_t arg2)
{
    if (layer < 0 || layer >= KEYMAP_LAYERS || code < 0 || code > 255) {
        return false;
    }
    if (type > ACT_MACRO || (type == ACT_DEAD && arg > 4) ||
        (type == ACT_MACRO && arg >= KEYMAP_MACROS)) {
        return false;
    }
    if ((type == ACT_LAYER_HOLD || type == ACT_LAYER_TOGGLE || type == ACT_LAYER_GOTO || type == ACT_TAP_LAYER) &&
        arg >= KEYMAP_LAYERS) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_map[layer][code].type = type;
    s_map[layer][code].arg = arg;
    s_map[layer][code].arg2 = arg2;
    bool ok = save_nvs();
    xSemaphoreGive(s_lock);
    return ok;
}

void keymap_reset(int layer)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (layer < 0) {
        memset(s_map, 0, sizeof(s_map));
        s_tap_ms = 200;
        s_base = 0;
        s_toggle = 0;
        s_locked_mods = 0;
        memset(s_moment, 0, sizeof(s_moment));
        memset(s_mod_count, 0, sizeof(s_mod_count));
        memset(s_down_type, 0, sizeof(s_down_type));
        s_nkeys = 0;
        s_pulse = 0;
        s_pulse_mods = 0;
        s_after = 0;
        s_dead = 0xff;
        s_seq_n = 0;
        s_solo = 0;
        memset(s_macros, 0, sizeof(s_macros));
        memset(s_down_mod, 0, sizeof(s_down_mod));
    } else if (layer < KEYMAP_LAYERS) {
        memset(s_map[layer], 0, sizeof(s_map[layer]));
    }
    save_nvs();
    rebuild();
    xSemaphoreGive(s_lock);
}

static int hex_nibble(char c);

bool keymap_set_macro(int layer, int code, const uint8_t *mod, const uint8_t *key, int n)
{
    if (layer < 0 || layer >= KEYMAP_LAYERS || code < 0 || code > 255 || !mod || !key ||
        n < 1 || n > KEYMAP_MACRO_STEPS) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = -1;
    if (s_map[layer][code].type == ACT_MACRO && s_map[layer][code].arg < KEYMAP_MACROS) {
        slot = s_map[layer][code].arg;
    } else {
        bool used[KEYMAP_MACROS] = {0};
        for (int L = 0; L < KEYMAP_LAYERS; L++) {
            for (int c = 0; c < 256; c++) {
                if (s_map[L][c].type == ACT_MACRO && s_map[L][c].arg < KEYMAP_MACROS) {
                    used[s_map[L][c].arg] = true;
                }
            }
        }
        for (int i = 0; i < KEYMAP_MACROS; i++) {
            if (!used[i]) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        xSemaphoreGive(s_lock);
        return false;
    }
    s_macros[slot].n = (uint8_t)n;
    memcpy(s_macros[slot].mod, mod, (size_t)n);
    memcpy(s_macros[slot].key, key, (size_t)n);
    s_map[layer][code].type = ACT_MACRO;
    s_map[layer][code].arg = (uint8_t)slot;
    s_map[layer][code].arg2 = (uint8_t)n;
    bool ok = save_nvs();
    xSemaphoreGive(s_lock);
    return ok;
}

void keymap_write_macros(char *dst, size_t n)
{
    static const char *H = "0123456789abcdef";
    size_t need = KEYMAP_MACROS * (1 + KEYMAP_MACRO_STEPS * 2) * 2 + 1;
    if (n < need) {
        if (n) {
            dst[0] = 0;
        }
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t o = 0;
    for (int i = 0; i < KEYMAP_MACROS; i++) {
        uint8_t bytes[1 + KEYMAP_MACRO_STEPS * 2] = {0};
        uint8_t len = s_macros[i].n;
        if (len > KEYMAP_MACRO_STEPS) {
            len = 0;
        }
        bytes[0] = len;
        for (int s = 0; s < len; s++) {
            bytes[1 + s] = s_macros[i].mod[s];
            bytes[1 + KEYMAP_MACRO_STEPS + s] = s_macros[i].key[s];
        }
        for (size_t b = 0; b < sizeof(bytes); b++) {
            dst[o++] = H[bytes[b] >> 4];
            dst[o++] = H[bytes[b] & 0x0f];
        }
    }
    dst[o] = 0;
    xSemaphoreGive(s_lock);
}

bool keymap_load_macros(const char *hex)
{
    const size_t each = (1 + KEYMAP_MACRO_STEPS * 2) * 2;
    const size_t full = KEYMAP_MACROS * each;
    if (!hex || strlen(hex) != full) {
        return false;
    }
    macro_t fresh[KEYMAP_MACROS];
    memset(fresh, 0, sizeof(fresh));
    for (int i = 0; i < KEYMAP_MACROS; i++) {
        const char *p = hex + (size_t)i * each;
        int n0 = hex_nibble(p[0]);
        int n1 = hex_nibble(p[1]);
        if (n0 < 0 || n1 < 0) {
            return false;
        }
        int len = (n0 << 4) | n1;
        if (len > KEYMAP_MACRO_STEPS) {
            return false;
        }
        fresh[i].n = (uint8_t)len;
        for (int s = 0; s < KEYMAP_MACRO_STEPS; s++) {
            int a = hex_nibble(p[2 + s * 2]);
            int b = hex_nibble(p[3 + s * 2]);
            int c = hex_nibble(p[2 + KEYMAP_MACRO_STEPS * 2 + s * 2]);
            int d = hex_nibble(p[3 + KEYMAP_MACRO_STEPS * 2 + s * 2]);
            if (a < 0 || b < 0 || c < 0 || d < 0) {
                return false;
            }
            fresh[i].mod[s] = (uint8_t)((a << 4) | b);
            fresh[i].key[s] = (uint8_t)((c << 4) | d);
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_macros, fresh, sizeof(s_macros));
    bool ok = save_nvs();
    xSemaphoreGive(s_lock);
    return ok;
}

void keymap_set_host(uint8_t host)
{
    if (host > 3) {
        host = 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_host = host;
    save_nvs();
    xSemaphoreGive(s_lock);
}

uint8_t keymap_host(void)
{
    return s_host;
}

void keymap_set_taphold(uint16_t ms)
{
    if (ms < 50) {
        ms = 50;
    }
    if (ms > 1000) {
        ms = 1000;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_tap_ms = ms;
    save_nvs();
    xSemaphoreGive(s_lock);
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

bool keymap_load_hex(const char *hex, int tap)
{
    if (!hex) {
        return false;
    }
    size_t len = strlen(hex);
    const size_t full = KEYMAP_LAYERS * 256 * 6;
    const size_t old4 = 4 * 256 * 6;
    if (len != full && len != old4) {
        return false;
    }
    int layers = len == full ? KEYMAP_LAYERS : 4;
    action_t *fresh = calloc(KEYMAP_LAYERS * 256, sizeof(action_t));
    if (!fresh) {
        return false;
    }
    for (int i = 0; i < layers * 256; i++) {
        int n0 = hex_nibble(hex[i * 6]);
        int n1 = hex_nibble(hex[i * 6 + 1]);
        int n2 = hex_nibble(hex[i * 6 + 2]);
        int n3 = hex_nibble(hex[i * 6 + 3]);
        int n4 = hex_nibble(hex[i * 6 + 4]);
        int n5 = hex_nibble(hex[i * 6 + 5]);
        if (n0 < 0 || n1 < 0 || n2 < 0 || n3 < 0 || n4 < 0 || n5 < 0) {
            free(fresh);
            return false;
        }
        fresh[i].type = (uint8_t)((n0 << 4) | n1);
        fresh[i].arg = (uint8_t)((n2 << 4) | n3);
        fresh[i].arg2 = (uint8_t)((n4 << 4) | n5);
        if (fresh[i].type > ACT_MACRO || (fresh[i].type == ACT_DEAD && fresh[i].arg > 4) ||
            (fresh[i].type == ACT_MACRO && fresh[i].arg >= KEYMAP_MACROS)) {
            free(fresh);
            return false;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_map, fresh, sizeof(s_map));
    if (tap >= 50 && tap <= 1000) {
        s_tap_ms = (uint16_t)tap;
    }
    bool ok = save_nvs();
    xSemaphoreGive(s_lock);
    free(fresh);
    return ok;
}

void keymap_write_hex(char *dst, size_t n)
{
    static const char *H = "0123456789abcdef";
    size_t need = KEYMAP_LAYERS * 256 * 6 + 1;
    if (n < need) {
        if (n) {
            dst[0] = 0;
        }
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t o = 0;
    for (int layer = 0; layer < KEYMAP_LAYERS; layer++) {
        for (int code = 0; code < 256; code++) {
            uint8_t b[3] = {s_map[layer][code].type, s_map[layer][code].arg, s_map[layer][code].arg2};
            for (int i = 0; i < 3; i++) {
                dst[o++] = H[b[i] >> 4];
                dst[o++] = H[b[i] & 0x0f];
            }
        }
    }
    dst[o] = 0;
    xSemaphoreGive(s_lock);
}

int keymap_active_layer(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int top = s_base;
    for (int i = 0; i < KEYMAP_LAYERS; i++) {
        if (layer_on(i) && i > top) {
            top = i;
        }
    }
    xSemaphoreGive(s_lock);
    return top;
}

uint8_t keymap_mods(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t mods = mods_now();
    xSemaphoreGive(s_lock);
    return mods;
}

uint16_t keymap_taphold(void)
{
    return s_tap_ms;
}

uint8_t keymap_last(void)
{
    return s_last;
}
