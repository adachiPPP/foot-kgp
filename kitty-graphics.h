#pragma once

#include <stddef.h>
#include "terminal.h"

void kitty_graphics(struct terminal *term, const char *data, size_t len);
void kitty_graphics_sweep(struct terminal *term);

void kitty_graphics_fini(struct terminal *term);
void kitty_graphics_reset(struct terminal *term);
void kitty_graphics_clear_screen(struct terminal *term);
void kitty_graphics_clear_scrollback(struct terminal *term);
void kitty_graphics_clear_grid(struct terminal *term, struct grid *grid);
