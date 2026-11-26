#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "esp_log.h"
#include "usb/usb_host.h"
#include "usb/hid_host.h"

#include "usb_kbd.h"

static const char *TAG = "usb-kbd";

typedef struct {
    hid_host_device_handle_t handle;
    hid_host_driver_event_t event;
} usb_evt_t;

static QueueHandle_t s_events;
static usb_kbd_report_fn s_on_report;
static TaskHandle_t s_lib_task;
static TaskHandle_t s_evt_task;
static hid_host_device_handle_t s_kbd;
static volatile bool s_owns;
static volatile bool s_connected;
static volatile bool s_stop;
static char s_name[33];
static uint8_t s_leds;
static volatile bool s_leds_known;
static volatile bool s_leds_dirty;

static void copy_product(const wchar_t *wide)
{
    size_t n = 0;
    if (!wide) {
        s_name[0] = 0;
        return;
    }
    for (size_t i = 0; wide[i] && n + 1 < sizeof(s_name); i++) {
        wchar_t c = wide[i];
        if (c >= 32 && c < 127) {
            s_name[n++] = (char)c;
        }
    }
    s_name[n] = 0;
}

static void push_report(const uint8_t *data, size_t len)
{
    uint8_t report[8] = {0};
    if (!s_on_report || !data) {
        return;
    }
    if (len == 8) {
        memcpy(report, data, 8);
    } else if (len == 7) {
        report[0] = data[0];
        memcpy(&report[2], &data[1], 6);
    } else if (len == 9) {
        memcpy(report, data + 1, 8);
    } else {
        static int logged;
        if (!logged) {
            ESP_LOGI(TAG, "ignoring USB report len %u", (unsigned)len);
            logged = 1;
        }
        return;
    }
    s_on_report(report);
}

static void interface_cb(hid_host_device_handle_t handle, const hid_host_interface_event_t event, void *arg)
{
    (void)arg;
    uint8_t data[64];
    size_t len = 0;

    switch (event) {
    case HID_HOST_INTERFACE_EVENT_INPUT_REPORT:
        if (handle != s_kbd) {
            break;
        }
        if (hid_host_device_get_raw_input_report_data(handle, data, sizeof(data), &len) == ESP_OK) {
            push_report(data, len);
        }
        break;
    case HID_HOST_INTERFACE_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "USB keyboard unplugged");
        if (handle == s_kbd) {
            s_kbd = NULL;
            s_connected = false;
            uint8_t empty[8] = {0};
            if (s_on_report) {
                s_on_report(empty);
            }
        }
        hid_host_device_close(handle);
        break;
    case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR:
        ESP_LOGW(TAG, "USB keyboard transfer error");
        break;
    default:
        break;
    }
}

static void send_leds(void)
{
    if (!s_leds_dirty || !s_kbd) {
        return;
    }
    s_leds_dirty = false;
    uint8_t value = s_leds;
    esp_err_t err = hid_class_request_set_report(s_kbd, HID_REPORT_TYPE_OUTPUT, 0, &value, 1);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "lock lights %02x %s", value, esp_err_to_name(err));
    }
}

static void open_keyboard(hid_host_device_handle_t handle)
{
    hid_host_dev_params_t params;
    if (hid_host_device_get_params(handle, &params) != ESP_OK) {
        return;
    }
    if (params.proto != HID_PROTOCOL_KEYBOARD) {
        ESP_LOGI(TAG, "HID interface protocol %u left closed", params.proto);
        return;
    }
    if (s_kbd) {
        return;
    }
    const hid_host_device_config_t cfg = {
        .callback = interface_cb,
        .callback_arg = NULL,
    };
    if (hid_host_device_open(handle, &cfg) != ESP_OK) {
        ESP_LOGW(TAG, "could not open the USB keyboard");
        return;
    }
    if (params.sub_class == HID_SUBCLASS_BOOT_INTERFACE) {
        esp_err_t err = hid_class_request_set_protocol(handle, HID_REPORT_PROTOCOL_BOOT);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "boot protocol not accepted: %s", esp_err_to_name(err));
        }
        hid_class_request_set_idle(handle, 0, 0);
    }
    if (hid_host_device_start(handle) != ESP_OK) {
        ESP_LOGW(TAG, "could not start the USB keyboard");
        hid_host_device_close(handle);
        return;
    }
    hid_host_dev_info_t info;
    s_name[0] = 0;
    if (hid_host_get_device_info(handle, &info) == ESP_OK) {
        copy_product(info.iProduct);
        ESP_LOGI(TAG, "USB keyboard %04x:%04x %s", info.VID, info.PID, s_name[0] ? s_name : "");
    } else {
        ESP_LOGI(TAG, "USB keyboard connected");
    }
    s_kbd = handle;
    s_connected = true;
    s_leds_dirty = s_leds_known;
    send_leds();
}

static void evt_task(void *arg)
{
    (void)arg;
    usb_evt_t evt;
    while (!s_stop) {
        if (xQueueReceive(s_events, &evt, pdMS_TO_TICKS(100)) == pdTRUE && !s_stop) {
            if (evt.event == HID_HOST_DRIVER_EVENT_CONNECTED) {
                open_keyboard(evt.handle);
            }
        }
        send_leds();
    }
    s_evt_task = NULL;
    vTaskDelete(NULL);
}

static void driver_cb(hid_host_device_handle_t handle, const hid_host_driver_event_t event, void *arg)
{
    (void)arg;
    if (!s_events || s_stop) {
        return;
    }
    usb_evt_t evt = {
        .handle = handle,
        .event = event,
    };
    xQueueSend(s_events, &evt, 0);
}

static void lib_task(void *arg)
{
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .root_port_unpowered = false,
        .intr_flags = ESP_INTR_FLAG_LOWMED,
    };
    ESP_ERROR_CHECK(usb_host_install(&host_config));
    xTaskNotifyGive(arg);

    bool all_free = false;
    while (!all_free) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            /* No device was attached, so free_all finishes immediately and
             * does not raise ALL_FREE. Waiting for that flag hangs the port. */
            if (usb_host_device_free_all() == ESP_OK) {
                all_free = true;
            }
        }
        if (flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) {
            all_free = true;
        }
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_ERROR_CHECK(usb_host_uninstall());
    xTaskNotifyGive(arg);
    vTaskDelete(NULL);
}

bool usb_kbd_probe(usb_kbd_report_fn on_report, uint32_t wait_ms)
{
    s_on_report = on_report;
    s_stop = false;
    s_connected = false;
    s_owns = false;
    s_kbd = NULL;
    s_events = xQueueCreate(8, sizeof(usb_evt_t));
    if (!s_events) {
        return false;
    }
    if (xTaskCreatePinnedToCore(lib_task, "usb_lib", 4096, xTaskGetCurrentTaskHandle(), 2, &s_lib_task, 0) != pdPASS) {
        return false;
    }
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000)) == 0) {
        ESP_LOGE(TAG, "USB host did not start");
        return false;
    }
    const hid_host_driver_config_t cfg = {
        .create_background_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = 0,
        .callback = driver_cb,
        .callback_arg = NULL,
    };
    ESP_ERROR_CHECK(hid_host_install(&cfg));
    if (xTaskCreate(evt_task, "usb_kbd", 6144, NULL, 4, &s_evt_task) != pdPASS) {
        hid_host_uninstall();
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000));
        return false;
    }

    ESP_LOGI(TAG, "looking for a wired keyboard");
    TickType_t start = xTaskGetTickCount();
    bool saw_device = false;
    while (!s_connected && (xTaskGetTickCount() - start) < pdMS_TO_TICKS(wait_ms)) {
        usb_host_lib_info_t info;
        if (!saw_device && usb_host_lib_info(&info) == ESP_OK && info.num_devices > 0) {
            saw_device = true;
            ESP_LOGI(TAG, "USB device present, waiting for its keyboard interface");
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_connected) {
        s_owns = true;
        ESP_LOGI(TAG, "wired keyboard stays on this port; keys go out over Bluetooth");
        return true;
    }

    s_stop = true;
    for (int i = 0; i < 30 && s_evt_task; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_LOGW(TAG, "no wired keyboard, the USB port will be a keyboard toward the PC");
    hid_host_uninstall();
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000));
    return false;
}

bool usb_kbd_owns_port(void)
{
    return s_owns;
}

bool usb_kbd_connected(void)
{
    return s_connected;
}

void usb_kbd_copy_name(char *dst, size_t n)
{
    if (!dst || n == 0) {
        return;
    }
    const char *src = s_name[0] ? s_name : "USB keyboard";
    strncpy(dst, src, n - 1);
    dst[n - 1] = 0;
}

void usb_kbd_set_leds(uint8_t leds)
{
    s_leds = leds;
    s_leds_known = true;
    s_leds_dirty = true;
}
