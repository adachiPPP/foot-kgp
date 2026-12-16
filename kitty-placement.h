#pragma once

#include <stdbool.h>
#include <pixman.h>
#include "terminal.h"
#include "kitty-graphics.h"

struct kitty_image *kitty_image_find(struct terminal *term, uint32_t internal_id);

const char *kitty_placement_create(
    struct terminal *term, struct kitty_image *img,
    uint32_t placement_id, int32_t z, int x_offset, int y_offset,
    int src_x, int src_y, int src_w, int src_h,
    int cols, int rows, bool move_cursor);

void kitty_placement_remove(struct terminal *term, struct grid *grid,
                           struct kitty_placement *p);
void kitty_placement_remove_image(struct terminal *term, uint32_t image_id);
void kitty_placement_free_all(struct grid *grid);
void kitty_placement_free_canvas(struct kitty_placement *p);
void kitty_placement_mark_image_dirty(struct terminal *term, uint32_t image_id);

void kitty_placement_scroll_up(struct terminal *term, struct grid *grid, int rows);
void kitty_placement_scroll_down(struct terminal *term, struct grid *grid, int rows);
void kitty_placement_erase_screen(struct terminal *term, struct grid *grid);
void kitty_placement_erase_scrollback(struct terminal *term, struct grid *grid);
void kitty_placement_erase_all(struct terminal *term, struct grid *grid);

void kitty_placement_prepare(struct terminal *term);

size_t kitty_placement_canvas_bytes(struct terminal *term);

bool kitty_placement_has_under(const struct terminal *term);

void kitty_placement_render_under(
    struct terminal *term, pixman_image_t *pix, pixman_region32_t *damage,
    int view_row, int col, int cols, bool default_bg);

void kitty_placement_render_over(
    struct terminal *term, pixman_image_t *pix, pixman_region32_t *damage,
    int view_row);
