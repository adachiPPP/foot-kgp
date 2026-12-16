#pragma once

#include <stdbool.h>
#include <pixman.h>
#include "terminal.h"

bool cursor_trail_update(struct terminal *term);

void cursor_trail_draw(struct terminal *term, pixman_image_t *pix, pixman_region32_t *damage);
