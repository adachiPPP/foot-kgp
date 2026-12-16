#include "cursor-trail.h"

#include <math.h>
#include <string.h>
#include <time.h>

#define LOG_MODULE "cursor-trail"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "grid.h"
#include "macros.h"
#include "util.h"

enum { TL, TR, BR, BL };

static uint64_t
now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void
cell_corners(const struct terminal *term, int row, int col, float x[4], float y[4])
{
    const float x0 = term->margins.left + col * term->cell_width;
    const float y0 = term->margins.top + row * term->cell_height;
    const float x1 = x0 + term->cell_width;
    const float y1 = y0 + term->cell_height;

    x[TL] = x0; y[TL] = y0;
    x[TR] = x1; y[TR] = y0;
    x[BR] = x1; y[BR] = y1;
    x[BL] = x0; y[BL] = y1;
}

static void
mark_rect_dirty(struct terminal *term, int x0, int y0, int x1, int y1)
{
    const int cw = term->cell_width;
    const int ch = term->cell_height;

    const int row0 = max(0, (y0 - term->margins.top) / ch);
    const int row1 = min(term->rows - 1, (y1 - term->margins.top) / ch);
    const int col0 = max(0, (x0 - term->margins.left) / cw);
    const int col1 = min(term->cols - 1, (x1 - term->margins.left) / cw);

    if (x1 <= x0 || y1 <= y0 || row0 > row1 || col0 > col1)
        return;

    for (int r = row0; r <= row1; r++) {
        struct row *row = grid_row_in_view(term->grid, r);
        row->dirty = true;

        for (int c = col0; c <= col1; c++)
            row->cells[c].attrs.clean = 0;
    }
}

static void
trail_bbox(const struct cursor_trail *t, int *x0, int *y0, int *x1, int *y1)
{
    float fx0 = t->x[0], fy0 = t->y[0], fx1 = t->x[0], fy1 = t->y[0];

    for (int i = 1; i < 4; i++) {
        fx0 = min(fx0, t->x[i]);
        fy0 = min(fy0, t->y[i]);
        fx1 = max(fx1, t->x[i]);
        fy1 = max(fy1, t->y[i]);
    }

    *x0 = (int)floorf(fx0) - 1;
    *y0 = (int)floorf(fy0) - 1;
    *x1 = (int)ceilf(fx1) + 1;
    *y1 = (int)ceilf(fy1) + 1;
}

static void
start_or_retarget(struct terminal *term, struct cursor_trail *t,
                   struct coord from, struct coord to, bool start)
{
    const struct config *conf = term->conf;

    float fx[4], fy[4], tx[4], ty[4];
    cell_corners(term, from.row, from.col, fx, fy);
    cell_corners(term, to.row, to.col, tx, ty);

    if (start) {
        memcpy(t->x, fx, sizeof(fx));
        memcpy(t->y, fy, sizeof(fy));
    }

    memcpy(t->tx, tx, sizeof(tx));
    memcpy(t->ty, ty, sizeof(ty));

    const float dx = tx[TL] - fx[TL];
    const float dy = ty[TL] - fy[TL];

    const float ox[4] = {-0.5f, 0.5f, 0.5f, -0.5f};
    const float oy[4] = {-0.5f, -0.5f, 0.5f, 0.5f};

    for (int i = 0; i < 4; i++) {
        const bool leading = ox[i] * dx + oy[i] * dy > 0.;
        t->decay[i] = leading ? conf->cursor.trail.decay_fast : conf->cursor.trail.decay_slow;
    }
}

bool
cursor_trail_update(struct terminal *term)
{
    struct cursor_trail *t = &term->cursor_trail;
    const struct config *conf = term->conf;
    const uint64_t now = now_ns();

    const bool scrolled_back = term->grid->view != term->grid->offset;
    const bool visible = !term->hide_cursor && !scrolled_back && term->kbd_focus;

    if (!conf->cursor.trail.enabled || !visible) {
        if (t->animating) {
            int x0, y0, x1, y1;
            trail_bbox(t, &x0, &y0, &x1, &y1);
            mark_rect_dirty(term, x0, y0, x1, y1);
        }

        t->animating = false;
        t->initialized = false;
        return false;
    }

    const struct coord cur = term->grid->cursor.point;

    if (!t->initialized) {
        t->initialized = true;
        t->pos = cur;
        t->moved_at_ns = now;
        t->frame_ns = now;
    }

    if (cur.row != t->pos.row || cur.col != t->pos.col) {
        const int dx = cur.col - t->pos.col;
        const int dy = cur.row - t->pos.row;

        const bool far_enough =
            abs(dx) >= (int)conf->cursor.trail.threshold_x ||
            abs(dy) >= (int)conf->cursor.trail.threshold_y;

        const bool still_long_enough =
            now - t->moved_at_ns >= (uint64_t)conf->cursor.trail.delay_ms * 1000000ull;

        if (t->animating) {
            int x0, y0, x1, y1;
            trail_bbox(t, &x0, &y0, &x1, &y1);
            mark_rect_dirty(term, x0, y0, x1, y1);

            start_or_retarget(term, t, t->pos, cur, false);
        } else if (far_enough && still_long_enough) {
            start_or_retarget(term, t, t->pos, cur, true);
            t->animating = true;
            t->frame_ns = now;
        }

        t->pos = cur;
        t->moved_at_ns = now;
    }

    if (!t->animating)
        return false;

    const float dt = (float)(now - t->frame_ns) / 1e9f;
    t->frame_ns = now;

    int x0, y0, x1, y1;
    trail_bbox(t, &x0, &y0, &x1, &y1);
    mark_rect_dirty(term, x0, y0, x1, y1);

    bool done = true;
    for (int i = 0; i < 4; i++) {
        const float a = 1. - expf(-dt / t->decay[i]);
        t->x[i] += (t->tx[i] - t->x[i]) * a;
        t->y[i] += (t->ty[i] - t->y[i]) * a;

        if (fabsf(t->tx[i] - t->x[i]) > 0.5f || fabsf(t->ty[i] - t->y[i]) > 0.5f)
            done = false;
    }

    if (done) {
        memcpy(t->x, t->tx, sizeof(t->x));
        memcpy(t->y, t->ty, sizeof(t->y));
        t->animating = false;
    }

    trail_bbox(t, &x0, &y0, &x1, &y1);
    mark_rect_dirty(term, x0, y0, x1, y1);

    return t->animating;
}

static pixman_fixed_t
fix(float v)
{
    return pixman_double_to_fixed(v);
}

void
cursor_trail_draw(struct terminal *term, pixman_image_t *pix, pixman_region32_t *damage)
{
    struct cursor_trail *t = &term->cursor_trail;
    const struct config *conf = term->conf;

    if (!t->animating)
        return;

    int x0, y0, x1, y1;
    trail_bbox(t, &x0, &y0, &x1, &y1);

    x0 = max(x0, 0);
    y0 = max(y0, 0);
    x1 = min(x1, term->width);
    y1 = min(y1, term->height);
    if (x1 <= x0 || y1 <= y0)
        return;

    const int cur_x0 = term->margins.left + t->pos.col * term->cell_width;
    const int cur_y0 = term->margins.top + t->pos.row * term->cell_height;

    pixman_region32_t clip, cursor;
    pixman_region32_init_rect(&clip, x0, y0, x1 - x0, y1 - y0);
    pixman_region32_init_rect(
        &cursor, cur_x0, cur_y0, term->cell_width, term->cell_height);
    pixman_region32_subtract(&clip, &clip, &cursor);
    pixman_region32_fini(&cursor);

    uint32_t color = conf->cursor.trail.color;
    if (color == 0) {
        color = term->colors.cursor_bg >> 31
            ? term->colors.cursor_bg
            : term->colors.fg;
    }

    const pixman_color_t c = {
        .red = ((color >> 16) & 0xff) * 257,
        .green = ((color >> 8) & 0xff) * 257,
        .blue = (color & 0xff) * 257,
        .alpha = 0xffff,
    };
    pixman_image_t *src = pixman_image_create_solid_fill(&c);

    pixman_image_set_clip_region32(pix, &clip);

    const pixman_triangle_t tris[2] = {
        {
            .p1 = {fix(t->x[TL]), fix(t->y[TL])},
            .p2 = {fix(t->x[TR]), fix(t->y[TR])},
            .p3 = {fix(t->x[BR]), fix(t->y[BR])},
        },
        {
            .p1 = {fix(t->x[TL]), fix(t->y[TL])},
            .p2 = {fix(t->x[BR]), fix(t->y[BR])},
            .p3 = {fix(t->x[BL]), fix(t->y[BL])},
        },
    };

    pixman_composite_triangles(
        PIXMAN_OP_OVER, src, pix, PIXMAN_a8, 0, 0, 0, 0, 2, tris);

    pixman_image_set_clip_region32(pix, NULL);
    pixman_image_unref(src);
    pixman_region32_fini(&clip);

    if (damage != NULL)
        pixman_region32_union_rect(damage, damage, x0, y0, x1 - x0, y1 - y0);
}
