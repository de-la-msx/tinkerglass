/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TG_PALETTE_H
#define TG_PALETTE_H

#include <stdint.h>
#include "tg_contract.h"

enum tg_palette_role {
    TG_PAL_BG_BOTTOM,
    TG_PAL_LINE,
    TG_PAL_TEXT,
    TG_PAL_MUTED,
    TG_PAL_ACCENT,
    TG_PAL_ACCENT_INK,
    TG_PAL_MARK_END,
    TG_PAL_OFF,
    TG_PAL_CARD,
    TG_PAL_CARD_EDGE,
    TG_PAL_RAIL,
    TG_PAL_RAIL_ROW,
    TG_PAL_TILE,
    TG_PAL_SELECTION,
    TG_PAL_CHIP,
    TG_PAL_DEEP,
    TG_PAL_COUNT
};

#define TG_PALETTE_MAGIC   0x5447504cu  /* "TGPL" */
#define TG_PALETTE_VERSION 1u
#define TG_PALETTE_FILE    TG_FILE_UI_PALETTE /* under TG_PATH_RUN */

/* Straight-alpha 0xAARRGGBB; warning, error and status colors stay independent. */
typedef struct {
    uint32_t color[TG_PAL_COUNT];
} tg_palette;

typedef struct {
    uint32_t magic;
    uint32_t version;
    tg_palette palette;
} tg_palette_file;

/* Shapes of a theme, optional: a file of TG_PALETTE_VERSION_STYLED carries them after the
 * palette. All zero is the toolkit's own look. Colors are straight-alpha 0xAARRGGBB. */
#define TG_PALETTE_VERSION_STYLED 2u
#define TG_STYLE_BEVEL    1u   /* panels and rows get a raised two-tone edge, not an outline */
#define TG_STYLE_CHECKBOX 2u   /* a switch draws as a check box */
#define TG_STYLE_TRACKBAR 4u   /* a slider draws as a groove with a tall thumb and tick marks */

typedef struct {
    uint32_t flags;                              /* TG_STYLE_* */
    uint32_t square;                             /* corner radii shrink by this percent; 100: square */
    uint32_t bevel_light, bevel_dark;            /* the two tones of a bevel */
    uint32_t title_from, title_to, title_text;   /* band behind headings; title_from alpha 0: none */
    uint32_t field, field_edge, check, thumb;    /* check box, and a trackbar's thumb */
    uint32_t modal;                              /* dialogs and lists; alpha 0: the card's color */
} tg_style;

typedef struct {
    tg_palette_file head;                        /* version TG_PALETTE_VERSION_STYLED */
    tg_style style;
} tg_style_file;

#endif
