#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define BRIDGE_NAME "S3 Key Bridge"
#define BRIDGE_SSID "S3-Key-Bridge"
#define BRIDGE_PASS "keybridge"

void portal_start(void);
void portal_copy_pass(char *dst, size_t n);
bool portal_set_pass(const char *pass);
void bridge_status_json(char *dst, size_t n);
void bridge_devices_json(char *dst, size_t n);
void bridge_connect_request(const uint8_t bda[6], uint8_t addr_type);
void bridge_forget(void);
void bridge_request_scan(void);
int bridge_output_mode(void);
bool bridge_set_output(int mode);
