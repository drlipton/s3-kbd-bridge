#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*usb_kbd_report_fn)(const uint8_t report[8]);

/* Listen on the native USB port for a wired keyboard.
 * A keyboard keeps the port as a host. No keyboard releases it so the
 * port can become a USB keyboard toward the PC. */
bool usb_kbd_probe(usb_kbd_report_fn on_report, uint32_t wait_ms);

bool usb_kbd_owns_port(void);
bool usb_kbd_connected(void);
void usb_kbd_copy_name(char *dst, size_t n);
void usb_kbd_set_leds(uint8_t leds);
