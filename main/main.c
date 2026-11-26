#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "class/hid/hid_device.h"

#include "esp_log.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "esp_bt.h"
#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
#include "esp_gattc_api.h"

#include "esp_hidh.h"
#include "esp_hidd.h"
#include "esp_hid_gap.h"
#include "nvs.h"

#include "bridge.h"
#include "keymap.h"
#include "usb_kbd.h"

static const char *TAG = "s3-kbd";

#define SCAN_SECONDS 2
#define KBD_IDLE_MS (5 * 60 * 1000)
#define NDEV 12

#define BIT_OPENED    BIT0
#define BIT_OPEN_FAIL BIT1
#define BIT_CLOSED    BIT2

static EventGroupHandle_t s_link_evt;
static QueueHandle_t s_reports;
static esp_hidd_dev_t *s_ble_out;
static volatile bool s_pc_ble;
static uint8_t s_out_mode;
static volatile bool s_scan_req;
static SemaphoreHandle_t s_mu;

typedef struct {
    uint8_t bda[6];
    uint8_t addr_type;
    int8_t rssi;
    char name[33];
} seen_t;

typedef struct {
    uint8_t bda[6];
    uint8_t addr_type;
    bool valid;
} peer_t;

static seen_t s_seen[NDEV];
static int s_nseen;
static peer_t s_saved;
static peer_t s_req;
static volatile bool s_kbd_on;
static volatile bool s_asleep;
static volatile bool s_releasing;
static volatile TickType_t s_idle_from;
static volatile esp_hidh_dev_t *s_open;
static char s_kbd_name[33];
static uint8_t s_last_in[8];
static bool s_have_in;

static const uint8_t s_kbd_report_map[] = {
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x01,        //   Report ID (1)
    0x05, 0x07,        //   Usage Page (Key Codes)
    0x19, 0xE0,        //   Usage Minimum (224)
    0x29, 0xE7,        //   Usage Maximum (231)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x08,        //   Report Count (8)
    0x81, 0x02,        //   Input (Data,Var,Abs) ; modifier
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x08,        //   Report Size (8)
    0x81, 0x01,        //   Input (Const) ; reserved
    0x95, 0x05,        //   Report Count (5)
    0x75, 0x01,        //   Report Size (1)
    0x05, 0x08,        //   Usage Page (LEDs)
    0x19, 0x01,        //   Usage Minimum (Num Lock)
    0x29, 0x05,        //   Usage Maximum (Kana)
    0x91, 0x02,        //   Output (Data,Var,Abs)
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x03,        //   Report Size (3)
    0x91, 0x01,        //   Output (Const)
    0x95, 0x06,        //   Report Count (6)
    0x75, 0x08,        //   Report Size (8)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x65,        //   Logical Maximum (101)
    0x05, 0x07,        //   Usage Page (Key Codes)
    0x19, 0x00,        //   Usage Minimum (0)
    0x29, 0x65,        //   Usage Maximum (101)
    0x81, 0x00,        //   Input (Data,Array) ; 6 keys
    0xC0,
};

static esp_hid_raw_report_map_t s_report_maps[] = {
    {
        .data = s_kbd_report_map,
        .len = sizeof(s_kbd_report_map),
    },
};

static esp_hid_device_config_t s_ble_cfg = {
    .vendor_id = 0x16C0,
    .product_id = 0x05DF,
    .version = 0x0100,
    .device_name = BRIDGE_NAME,
    .manufacturer_name = "S3 Bridge",
    .serial_number = "123456",
    .report_maps = s_report_maps,
    .report_maps_len = 1,
};

static const uint8_t s_usb_report_desc[] = {
    TUD_HID_REPORT_DESC_KEYBOARD(),
};

static const char *s_usb_strings[] = {
    (char[]){0x09, 0x04},
    "S3 Bridge",
    BRIDGE_NAME,
    "123456",
    "Keyboard",
};

#define USB_DESC_LEN (TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN)

static const uint8_t s_usb_config_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, USB_DESC_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_HID_DESCRIPTOR(0, 4, HID_ITF_PROTOCOL_KEYBOARD, sizeof(s_usb_report_desc), 0x81, 16, 4),
};

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;
    return s_usb_report_desc;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                               uint8_t *buffer, uint16_t reqlen)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0;
}

static uint8_t s_led_byte;
static bool s_led_valid;
static uint8_t s_led_sent = 0xff;

static void forward_leds(uint8_t leds)
{
    s_led_byte = leds;
    s_led_valid = true;
    usb_kbd_set_leds(leds);
    if (leds == s_led_sent) {
        return;
    }
    bool sent = usb_kbd_connected();
    esp_hidh_dev_t *dev = (esp_hidh_dev_t *)s_open;
    if (dev && s_kbd_on) {
        uint8_t value = leds;
        esp_err_t err = esp_hidh_dev_output_set(dev, 0, 1, &value, 1);
        if (err == ESP_OK) {
            sent = true;
        }
        ESP_LOGI(TAG, "lock lights %02x %s", leds, esp_err_to_name(err));
    } else if (sent) {
        ESP_LOGI(TAG, "lock lights %02x to the USB keyboard", leds);
    }
    if (sent) {
        s_led_sent = leds;
    }
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                           uint8_t const *buffer, uint16_t bufsize)
{
    (void)instance;
    (void)report_id;
    if (report_type == HID_REPORT_TYPE_OUTPUT && buffer && bufsize >= 1) {
        forward_leds(buffer[0]);
    }
}

static volatile bool s_usb_test;

static void usb_event(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    if (event->id == TINYUSB_EVENT_ATTACHED) {
        ESP_LOGI(TAG, "USB keyboard enumerated on the native USB port");
    } else if (event->id == TINYUSB_EVENT_DETACHED) {
        ESP_LOGI(TAG, "USB keyboard unplugged");
        s_usb_test = false;
    }
}

static bool send_usb_keys(uint8_t mods, const uint8_t keys[6])
{
    if (tud_suspended()) {
        tud_remote_wakeup();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!tud_mounted() || tud_suspended()) {
        return false;
    }
    for (int i = 0; i < 10 && !tud_hid_ready(); i++) {
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return tud_hid_keyboard_report(0, mods, keys);
}

static void usb_test_task(void *arg)
{
    (void)arg;
    const uint8_t a_key[6] = {0x04, 0, 0, 0, 0, 0};
    const uint8_t none[6] = {0, 0, 0, 0, 0, 0};
    while (1) {
        if (s_usb_test && tud_mounted()) {
            vTaskDelay(pdMS_TO_TICKS(600));
            if (send_usb_keys(0, a_key)) {
                vTaskDelay(pdMS_TO_TICKS(40));
                send_usb_keys(0, none);
                ESP_LOGI(TAG, "sent a USB test 'a'");
            } else {
                ESP_LOGW(TAG, "USB test key was not accepted");
            }
            s_usb_test = false;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

static void start_usb(void)
{
    tinyusb_config_t cfg = TINYUSB_DEFAULT_CONFIG(usb_event);
    cfg.descriptor.device = NULL;
    cfg.descriptor.full_speed_config = s_usb_config_desc;
    cfg.descriptor.string = s_usb_strings;
    cfg.descriptor.string_count = sizeof(s_usb_strings) / sizeof(s_usb_strings[0]);
#if TUD_OPT_HIGH_SPEED
    cfg.descriptor.high_speed_config = s_usb_config_desc;
#endif
    esp_err_t err = tinyusb_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB port was not started: %s", esp_err_to_name(err));
    }
}

static bool normalize_keyboard(const uint8_t *data, uint16_t len, uint8_t out[8])
{
    memset(out, 0, 8);
    if (!data || len < 2) {
        return false;
    }
    if (len == 7) {
        // modifier followed by six keycodes, reserved byte omitted
        out[0] = data[0];
        memcpy(&out[2], &data[1], 6);
        return true;
    }
    if (len == 8) {
        out[0] = data[0];
        memcpy(&out[2], &data[2], 6);
        return true;
    }
    // NKRO bitmap: modifiers, optional reserved byte, then one bit per keycode.
    out[0] = data[0];
    const uint8_t *bits = data + (len > 8 ? 2 : 1);
    int nbytes = (int)len - (int)(bits - data);
    int n = 0;
    for (int i = 0; i < nbytes && n < 6; i++) {
        for (int b = 0; b < 8 && n < 6; b++) {
            if (bits[i] & (1u << b)) {
                uint8_t code = (uint8_t)(i * 8 + b);
                if (code) {
                    out[2 + n++] = code;
                }
            }
        }
    }
    return true;
}

static void ingest_keyboard(const uint8_t report[8])
{
    if (s_have_in && memcmp(s_last_in, report, sizeof(s_last_in)) == 0) {
        return;
    }
    memcpy(s_last_in, report, sizeof(s_last_in));
    s_have_in = true;
    bool down = report[0] != 0;
    for (int i = 0; i < 6 && !down; i++) {
        down = report[2 + i] != 0;
    }
    if (down) {
        s_idle_from = 0;
    } else if (s_idle_from == 0) {
        TickType_t now = xTaskGetTickCount();
        s_idle_from = now ? now : 1;
    }
    keymap_on_report(report);
}

static void queue_report(const uint8_t report[8])
{
    if (!s_reports) {
        return;
    }
    if (xQueueSend(s_reports, report, 0) == pdTRUE) {
        return;
    }
    uint8_t old[8];
    xQueueReceive(s_reports, old, 0);
    xQueueSend(s_reports, report, 0);
}

static void mac_str(const uint8_t *b, char *s, size_t n)
{
    snprintf(s, n, "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]);
}

static void save_peer(void)
{
    nvs_handle_t h;
    if (nvs_open("bridge", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (s_saved.valid) {
        uint8_t blob[7];
        memcpy(blob, s_saved.bda, 6);
        blob[6] = s_saved.addr_type;
        nvs_set_blob(h, "peer", blob, sizeof(blob));
    } else {
        nvs_erase_key(h, "peer");
    }
    nvs_commit(h);
    nvs_close(h);
}

static void load_peer(void)
{
    nvs_handle_t h;
    if (nvs_open("bridge", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t blob[7];
    size_t sz = sizeof(blob);
    if (nvs_get_blob(h, "peer", blob, &sz) == ESP_OK && sz == sizeof(blob)) {
        memcpy(s_saved.bda, blob, 6);
        s_saved.addr_type = blob[6];
        s_saved.valid = true;
    }
    uint8_t mode = 0;
    if (nvs_get_u8(h, "out", &mode) == ESP_OK && mode <= 2) {
        s_out_mode = mode;
    }
    nvs_close(h);
}

int bridge_output_mode(void)
{
    return s_out_mode;
}

bool bridge_set_output(int mode)
{
    if (mode < 0 || mode > 2) {
        return false;
    }
    s_out_mode = (uint8_t)mode;
    nvs_handle_t h;
    if (nvs_open("bridge", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "out", s_out_mode);
        nvs_commit(h);
        nvs_close(h);
    }
    return true;
}

void bridge_status_json(char *dst, size_t n)
{
    char name[40] = {0};
    bool kbd = s_kbd_on || usb_kbd_connected();
    if (usb_kbd_connected() && !s_kbd_on) {
        usb_kbd_copy_name(name, sizeof(name));
    } else {
        strncpy(name, s_kbd_name, sizeof(name) - 1);
    }
    for (char *p = name; *p; p++) {
        if (*p == '"' || *p == '\\') {
            *p = ' ';
        }
    }
    char pass[40];
    portal_copy_pass(pass, sizeof(pass));
    const char *out = s_out_mode == 1 ? "usb" : s_out_mode == 2 ? "ble" : "auto";
    snprintf(dst, n,
             "{\"usb\":%s,\"pc\":%s,\"kbd\":%s,\"name\":\"%s\",\"layer\":%d,\"mods\":%u,\"last\":%u,\"out\":\"%s\",\"wifi\":\"%s\",\"sleep\":%s}",
             (tud_mounted() && !tud_suspended()) ? "true" : "false",
             s_pc_ble ? "true" : "false",
             kbd ? "true" : "false",
             name,
             keymap_active_layer(),
             keymap_mods(),
             keymap_last(),
             out,
             pass,
             (s_asleep && !kbd) ? "true" : "false");
}

void bridge_devices_json(char *dst, size_t n)
{
    char name[40] = {0};
    bool kbd = s_kbd_on;
    strncpy(name, s_kbd_name, sizeof(name) - 1);
    for (char *p = name; *p; p++) {
        if (*p == '"' || *p == '\\') {
            *p = ' ';
        }
    }
    int used = snprintf(dst, n, "{\"connected\":%s,\"name\":\"%s\",\"devices\":[",
                        kbd ? "true" : "false", name);
    if (used < 0 || (size_t)used >= n) {
        return;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    for (int i = 0; i < s_nseen && (size_t)used + 80 < n; i++) {
        char addr[20];
        char dname[40];
        mac_str(s_seen[i].bda, addr, sizeof(addr));
        strncpy(dname, s_seen[i].name, sizeof(dname) - 1);
        dname[sizeof(dname) - 1] = 0;
        for (char *p = dname; *p; p++) {
            if (*p == '"' || *p == '\\') {
                *p = ' ';
            }
        }
        int w = snprintf(dst + used, n - used, "%s{\"name\":\"%s\",\"addr\":\"%s\",\"type\":%u,\"rssi\":%d}",
                         i ? "," : "", dname, addr, s_seen[i].addr_type, s_seen[i].rssi);
        if (w < 0) {
            break;
        }
        used += w;
    }
    xSemaphoreGive(s_mu);
    snprintf(dst + used, n - used, "]}");
}

void bridge_connect_request(const uint8_t bda[6], uint8_t addr_type)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    memcpy(s_req.bda, bda, 6);
    s_req.addr_type = addr_type;
    s_req.valid = true;
    xSemaphoreGive(s_mu);
    esp_hidh_dev_t *open = (esp_hidh_dev_t *)s_open;
    if (open && s_kbd_on) {
        esp_hidh_dev_close(open);
    }
    ESP_LOGI(TAG, "pair request");
}

void bridge_forget(void)
{
    uint8_t bda[6];
    bool have = false;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (s_saved.valid) {
        memcpy(bda, s_saved.bda, 6);
        have = true;
    }
    s_saved.valid = false;
    s_req.valid = false;
    s_asleep = false;
    xSemaphoreGive(s_mu);
    save_peer();
    esp_hidh_dev_t *open = (esp_hidh_dev_t *)s_open;
    if (open && s_kbd_on) {
        esp_hidh_dev_close(open);
    }
    if (have) {
        esp_ble_remove_bond_device(bda);
    }
    ESP_LOGI(TAG, "forgot keyboard");
}

static void forward_task(void *arg)
{
    uint8_t report[8];
    bool have = false;
    bool noted_usb_priority = false;
    (void)arg;

    while (1) {
        if (!have && xQueueReceive(s_reports, report, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        have = true;
        bool host = usb_kbd_owns_port();
        bool usb_live = !host && tud_mounted() && !tud_suspended();
        if (!host && !usb_live && tud_suspended() && s_out_mode != 2) {
            tud_remote_wakeup();
        }
        usb_live = !host && tud_mounted() && !tud_suspended();
        bool use_usb = host ? false : s_out_mode == 1 ? usb_live : s_out_mode == 2 ? false : usb_live;
        bool use_ble = host ? (s_pc_ble && s_ble_out)
                            : s_out_mode == 2 ? (s_pc_ble && s_ble_out)
                                              : s_out_mode == 1 ? false : (!use_usb && s_pc_ble && s_ble_out);
        if (host && !noted_usb_priority) {
            ESP_LOGI(TAG, "USB port is reading a keyboard, so keys go out over Bluetooth");
            noted_usb_priority = true;
        }
        if (use_usb) {
            if (s_pc_ble && s_out_mode == 0 && !noted_usb_priority) {
                ESP_LOGI(TAG, "Native USB is connected, so BLE output is paused to avoid double keystrokes");
                noted_usb_priority = true;
            }
            if (!tud_hid_ready() || !tud_hid_keyboard_report(0, report[0], &report[2])) {
                vTaskDelay(pdMS_TO_TICKS(1));
                continue;
            }
            have = false;
        } else if (use_ble) {
            noted_usb_priority = false;
            if (esp_hidd_dev_input_set(s_ble_out, 0, 1, report, sizeof(report)) != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(2));
                continue;
            }
            have = false;
        } else if (tud_suspended() && s_out_mode != 2) {
            vTaskDelay(pdMS_TO_TICKS(2));
        } else {
            have = false;
        }
    }
}

static void hidh_callback(void *handler_args, esp_event_base_t base, int32_t id, void *event_data)
{
    esp_hidh_event_t event = (esp_hidh_event_t)id;
    esp_hidh_event_data_t *param = (esp_hidh_event_data_t *)event_data;
    (void)handler_args;
    (void)base;

    switch (event) {
    case ESP_HIDH_OPEN_EVENT:
        if (param->open.status == ESP_OK) {
            const char *name = esp_hidh_dev_name_get(param->open.dev);
            ESP_LOGI(TAG, "Keyboard connected: %s", name ? name : "");
            snprintf(s_kbd_name, sizeof(s_kbd_name), "%s", name ? name : "");
            s_open = param->open.dev;
            s_kbd_on = true;
            s_asleep = false;
            s_releasing = false;
            s_have_in = false;
            TickType_t now = xTaskGetTickCount();
            s_idle_from = now ? now : 1;
            s_led_sent = 0xff;
            if (s_led_valid) {
                forward_leds(s_led_byte);
            }
            esp_hidh_dev_dump(param->open.dev, stdout);
            xEventGroupSetBits(s_link_evt, BIT_OPENED);
        } else {
            ESP_LOGW(TAG, "Keyboard open failed");
            xEventGroupSetBits(s_link_evt, BIT_OPEN_FAIL);
        }
        break;
    case ESP_HIDH_INPUT_EVENT: {
        const uint8_t *data = param->input.data;
        uint16_t len = param->input.length;
        if (param->input.usage == ESP_HID_USAGE_MOUSE ||
            param->input.usage == ESP_HID_USAGE_CCONTROL) {
            break;
        }
        if (data && len == 16 && data[0] < 16) {
            data++;
            len = 15;
        }
        if (data && len == 9 && data[0] < 16) {
            data++;
            len--;
        }
        /* The 15-byte bitmap is a second copy of the same keys. Feeding it
         * beside the 8-byte report releases the key before USB has sent it. */
        if (len == 15) {
            break;
        }
        uint8_t report[8];
        bool keyboardish = param->input.usage == ESP_HID_USAGE_KEYBOARD ||
                           param->input.usage == ESP_HID_USAGE_GENERIC ||
                           param->input.usage == ESP_HID_USAGE_VENDOR;
        if (keyboardish && data && (len == 7 || len == 8 || len >= 10) &&
            normalize_keyboard(data, len, report)) {
            ingest_keyboard(report);
        } else {
            ESP_LOGI(TAG, "report %s id=%u len=%u", esp_hid_usage_str(param->input.usage),
                     param->input.report_id, len);
            if (data && len) {
                ESP_LOG_BUFFER_HEX(TAG, data, len);
            }
        }
        break;
    }
    case ESP_HIDH_CLOSE_EVENT:
        ESP_LOGW(TAG, "Keyboard disconnected");
        s_kbd_on = false;
        s_releasing = false;
        s_have_in = false;
        s_open = NULL;
        s_kbd_name[0] = 0;
        xEventGroupSetBits(s_link_evt, BIT_CLOSED);
        break;
    case ESP_HIDH_BATTERY_EVENT:
        ESP_LOGI(TAG, "Keyboard battery %d%%", param->battery.level);
        break;
    default:
        break;
    }
}

static void hidd_callback(void *handler_args, esp_event_base_t base, int32_t id, void *event_data)
{
    esp_hidd_event_t event = (esp_hidd_event_t)id;
    esp_hidd_event_data_t *param = (esp_hidd_event_data_t *)event_data;
    (void)handler_args;
    (void)base;

    switch (event) {
    case ESP_HIDD_START_EVENT:
        ESP_LOGI(TAG, "Advertising as \"%s\"", BRIDGE_NAME);
        esp_hid_ble_gap_adv_start();
        break;
    case ESP_HIDD_CONNECT_EVENT:
        s_pc_ble = true;
        ESP_LOGI(TAG, "PC connected over BLE");
        break;
    case ESP_HIDD_DISCONNECT_EVENT:
        s_pc_ble = false;
        ESP_LOGI(TAG, "PC disconnected over BLE, advertising again");
        esp_hid_ble_gap_adv_start();
        break;
    case ESP_HIDD_OUTPUT_EVENT:
        if (param->output.data && param->output.length >= 1) {
            forward_leds(param->output.data[0]);
        }
        break;
    default:
        break;
    }
}

static bool keep_result(const esp_hid_scan_result_t *r)
{
    if (r->transport != ESP_HID_TRANSPORT_BLE) {
        return false;
    }
    if (r->name && strcmp(r->name, BRIDGE_NAME) == 0) {
        return false;
    }
    if (r->usage == ESP_HID_USAGE_MOUSE || r->ble.appearance == 0x03C2) {
        return false;
    }
    return true;
}

static bool same_peer(const peer_t *p, const uint8_t *bda, uint8_t addr_type)
{
    return p->valid && p->addr_type == addr_type && memcmp(p->bda, bda, 6) == 0;
}

void bridge_request_scan(void)
{
    s_scan_req = true;
}

static int ap_clients(void)
{
    wifi_sta_list_t list = {0};
    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) {
        return 0;
    }
    return list.num;
}

static bool want_keyboard_scan(void)
{
    if (s_scan_req) {
        return true;
    }
    bool saved = false;
    if (s_mu && xSemaphoreTake(s_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        saved = s_saved.valid || s_req.valid;
        xSemaphoreGive(s_mu);
    }
    return saved;
}

static void release_for_sleep(const char *why)
{
    if (!s_kbd_on || s_releasing) {
        return;
    }
    s_releasing = true;
    s_asleep = true;
    ESP_LOGI(TAG, "%s", why);
    uint8_t empty[8] = {0};
    keymap_on_report(empty);
    esp_hidh_dev_t *dev = (esp_hidh_dev_t *)s_open;
    if (dev) {
        esp_hidh_dev_close(dev);
    }
}

static void consider_sleep(void)
{
    if (!s_kbd_on || s_releasing || s_idle_from == 0) {
        return;
    }
    TickType_t idle = xTaskGetTickCount() - s_idle_from;
    if (idle >= pdMS_TO_TICKS(KBD_IDLE_MS)) {
        release_for_sleep("no keys for 5 minutes, releasing Bluetooth so the keyboard can sleep");
    }
}

static void scan_task(void *arg)
{
    (void)arg;
    bool paused = false;
    while (1) {
        if (s_kbd_on) {
            EventBits_t bits = xEventGroupWaitBits(s_link_evt, BIT_CLOSED, pdTRUE, pdFALSE, pdMS_TO_TICKS(1000));
            if (!(bits & BIT_CLOSED)) {
                consider_sleep();
            }
            continue;
        }
        if (s_asleep && ap_clients() > 0 && !s_scan_req) {
            vTaskDelay(pdMS_TO_TICKS(2000));
        }

        /* An active BLE scan takes the radio away from the setup
         * network and Firefox reports that as a reset connection. */
        if (ap_clients() > 0 && !want_keyboard_scan()) {
            if (!paused) {
                ESP_LOGI(TAG, "setup client connected, BLE scan paused");
                paused = true;
            }
            vTaskDelay(pdMS_TO_TICKS(400));
            continue;
        }
        paused = false;
        s_scan_req = false;

        size_t count = 0;
        esp_hid_scan_result_t *results = NULL;
        uint32_t scan_for = s_asleep ? 1 : SCAN_SECONDS;
        if (esp_hid_scan(scan_for, &count, &results) != ESP_OK) {
            ESP_LOGW(TAG, "Scan failed");
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        seen_t fresh[NDEV];
        int nfresh = 0;
        esp_hid_scan_result_t *match = NULL;
        peer_t want = {0};
        xSemaphoreTake(s_mu, portMAX_DELAY);
        want = s_req.valid ? s_req : s_saved;
        xSemaphoreGive(s_mu);

        for (esp_hid_scan_result_t *r = results; r && nfresh < NDEV; r = r->next) {
            if (!keep_result(r)) {
                continue;
            }
            seen_t *d = &fresh[nfresh++];
            memset(d, 0, sizeof(*d));
            memcpy(d->bda, r->bda, 6);
            d->addr_type = r->ble.addr_type;
            d->rssi = r->rssi;
            if (r->name) {
                snprintf(d->name, sizeof(d->name), "%s", r->name);
            }
            if (want.valid && same_peer(&want, r->bda, r->ble.addr_type)) {
                match = r;
            }
        }
        xSemaphoreTake(s_mu, portMAX_DELAY);
        memcpy(s_seen, fresh, sizeof(fresh));
        s_nseen = nfresh;
        xSemaphoreGive(s_mu);
        ESP_LOGI(TAG, "scan: %d keyboard(s)", nfresh);

        if (!match) {
            esp_hid_scan_results_free(results);
            if (!s_pc_ble) {
                esp_hid_ble_gap_adv_start();
            }
            vTaskDelay(pdMS_TO_TICKS(s_asleep ? 2500 : 1500));
            continue;
        }

        ESP_LOGI(TAG, "Opening %s", match->name ? match->name : "(no name)");
        peer_t opening = {
            .addr_type = match->ble.addr_type,
            .valid = true,
        };
        memcpy(opening.bda, match->bda, 6);
        xEventGroupClearBits(s_link_evt, BIT_OPENED | BIT_OPEN_FAIL | BIT_CLOSED);
        esp_hidh_dev_t *dev = esp_hidh_dev_open(match->bda, match->transport, match->ble.addr_type);
        esp_hid_scan_results_free(results);
        if (!dev) {
            ESP_LOGW(TAG, "esp_hidh_dev_open failed");
            continue;
        }
        EventBits_t bits = xEventGroupWaitBits(s_link_evt, BIT_OPENED | BIT_OPEN_FAIL,
                                                pdTRUE, pdFALSE, pdMS_TO_TICKS(20000));
        if (!(bits & BIT_OPENED)) {
            ESP_LOGW(TAG, "Keyboard did not open. Clear its bond with the PC and pair it here.");
            continue;
        }
        xSemaphoreTake(s_mu, portMAX_DELAY);
        s_saved = opening;
        s_req.valid = false;
        xSemaphoreGive(s_mu);
        save_peer();
        if (!s_pc_ble) {
            esp_hid_ble_gap_adv_start();
        }
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "settings storage was full or unreadable (%s); clearing it", esp_err_to_name(ret));
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    ESP_LOGI(TAG, "Keyboard in over Bluetooth or the USB socket. Output is USB and BLE \"%s\".", BRIDGE_NAME);

    keymap_init();
    load_peer();
    s_mu = xSemaphoreCreateMutex();
    s_link_evt = xEventGroupCreate();
    s_reports = xQueueCreate(32, 8);
    keymap_set_emit(queue_report);
    ESP_ERROR_CHECK(s_mu && s_link_evt && s_reports ? ESP_OK : ESP_ERR_NO_MEM);
    portal_start();
    if (!usb_kbd_probe(ingest_keyboard, 6000)) {
        vTaskDelay(pdMS_TO_TICKS(100));
        start_usb();
    }

    ESP_ERROR_CHECK(esp_hid_gap_init(HID_HOST_MODE));
    ESP_ERROR_CHECK(esp_ble_gattc_register_callback(esp_hidh_gattc_event_handler));
    esp_hidh_config_t host_cfg = {
        .callback = hidh_callback,
        .event_stack_size = 4096,
        .callback_arg = NULL,
    };
    ESP_ERROR_CHECK(esp_hidh_init(&host_cfg));

    ESP_ERROR_CHECK(esp_hid_ble_gap_adv_init(ESP_HID_APPEARANCE_KEYBOARD, BRIDGE_NAME));
    ESP_ERROR_CHECK(esp_ble_gatts_register_callback(esp_hidd_gatts_event_handler));
    ESP_ERROR_CHECK(esp_hidd_dev_init(&s_ble_cfg, ESP_HID_TRANSPORT_BLE, hidd_callback, &s_ble_out));

    xTaskCreate(forward_task, "kbd_fwd", 4096, NULL, 5, NULL);
    xTaskCreate(usb_test_task, "usb_test", 3072, NULL, 3, NULL);
    xTaskCreate(scan_task, "kbd_scan", 8192, NULL, 4, NULL);
}
