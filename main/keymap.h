#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define KEYMAP_LAYERS 8

enum {
    ACT_TRANS = 0,
    ACT_KEY = 1,
    ACT_MOD_HOLD = 2,
    ACT_MOD_TOGGLE = 3,
    ACT_LAYER_HOLD = 4,
    ACT_LAYER_TOGGLE = 5,
    ACT_LAYER_GOTO = 6,
    ACT_TAP_LAYER = 7,
    ACT_TAP_MOD = 8,
    ACT_NONE = 9,
    ACT_DEAD = 10,
    ACT_MACRO = 11,
};

#define KEYMAP_MACROS 16
#define KEYMAP_MACRO_STEPS 8

typedef void (*keymap_emit_fn)(const uint8_t report[8]);

void keymap_init(void);
void keymap_set_emit(keymap_emit_fn fn);
void keymap_on_report(const uint8_t report[8]);

void keymap_set(int layer, int code, uint8_t type, uint8_t arg, uint8_t arg2);
bool keymap_set_macro(int layer, int code, const uint8_t *mod, const uint8_t *key, int n);
void keymap_write_macros(char *dst, size_t n);
bool keymap_load_macros(const char *hex);
void keymap_reset(int layer);
void keymap_set_taphold(uint16_t ms);
void keymap_set_host(uint8_t host);
uint8_t keymap_host(void);
bool keymap_load_hex(const char *hex, int tap);

void keymap_write_hex(char *dst, size_t n);
int keymap_active_layer(void);
uint8_t keymap_mods(void);
uint16_t keymap_taphold(void);
uint8_t keymap_last(void);
