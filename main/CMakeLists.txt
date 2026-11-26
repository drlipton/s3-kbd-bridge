idf_component_register(
    SRCS "main.c" "esp_hid_gap.c" "keymap.c" "web.c" "usb_kbd.c"
    INCLUDE_DIRS "."
    REQUIRES esp_hid esp_http_server esp_wifi esp_netif
    PRIV_REQUIRES nvs_flash esp_timer
    EMBED_FILES "page.html"
)
