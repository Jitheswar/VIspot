/* Keyboard -> virtual gamepad map for gameinput.dll (MIT OR Apache-2.0). */
#ifndef VS_GI_KEYMAP_H
#define VS_GI_KEYMAP_H
#include <stdint.h>
#include "gameinput.h"

/* Targets: 14 gamepad buttons, 2 triggers, 8 stick half-axes. */
enum {
    KM_A, KM_B, KM_X, KM_Y, KM_LB, KM_RB, KM_VIEW, KM_MENU, KM_LS, KM_RS,
    KM_DUP, KM_DDOWN, KM_DLEFT, KM_DRIGHT, KM_LT, KM_RT,
    KM_LXN, KM_LXP, KM_LYN, KM_LYP, KM_RXN, KM_RXP, KM_RYN, KM_RYP, KM_COUNT
};
#define KM_KEYS 4

typedef struct { uint8_t vk[KM_COUNT][KM_KEYS]; } vs_keymap;

void vs_keymap_defaults(vs_keymap *m);
/* Applies a spec (see analysis/input.md). Returns the number of bad entries. */
int vs_keymap_parse(vs_keymap *m, const char *spec);
/* Defaults, then VISPOT_INPUT_MAP_FILE contents, then VISPOT_INPUT_MAP. */
void vs_keymap_load(vs_keymap *m);
void vs_keymap_apply(const vs_keymap *m, const uint8_t down[256], gi_gamepad_state *pad);

#include <stddef.h>
uint32_t vs_keymap_button(const char *name, size_t len);

#endif
