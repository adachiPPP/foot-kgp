#include "kitty-placement.h"

#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#define LOG_MODULE "kitty-placement"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "grid.h"
#include "macros.h"
#include "render.h"
#include "util.h"
#include "xmalloc.h"

static int
sb_row_of(const struct terminal *term, const struct grid *grid, int abs_row)
{
    return grid_row_abs_to_sb(grid, term->rows, abs_row);
}

static int
sb_row_end(const struct terminal *term, const struct grid *grid,
           const struct kitty_placement *p)
{
    return sb_row_of(term, grid, (p->row + p->occ_rows - 1) & (grid->num_rows - 1));
}

struct kitty_image *
kitty_image_find(struct terminal *term, uint32_t internal_id)
{
    tll_foreach(term->kitty_graphics.images, it) {
        if (it->item.id == internal_id)
            return &it->item;
    }
    return NULL;
}

static void
placement_damage(struct terminal *term, struct grid *grid,
                 const struct kitty_placement *p)
{
    for (int k = 0; k < p->occ_rows; k++) {
        const int abs_row = (p->row + k) & (grid->num_rows - 1);
        struct row *row = grid->rows[abs_row];

        if (row == NULL)
            continue;

        row->dirty = true;

        const int end = min(p->col + p->occ_cols, term->cols);
        for (int c = p->col; c < end; c++)
            row->cells[c].attrs.clean = 0;
    }
}

void
kitty_placement_free_canvas(struct kitty_placement *p)
{
    if (p->canvas != NULL)
        pixman_image_unref(p->canvas);
    free(p->canvas_data);
    p->canvas = NULL;
    p->canvas_data = NULL;
}

void
kitty_placement_remove(struct terminal *term, struct grid *grid,
                       struct kitty_placement *p)
{
    placement_damage(term, grid, p);
    kitty_placement_free_canvas(p);

    tll_foreach(grid->kitty_placements, it) {
        if (&it->item == p) {
            tll_remove(grid->kitty_placements, it);
            return;
        }
    }

    BUG("kitty placement not found in its grid");
}

static void
insert_sorted(struct grid *grid, const struct kitty_placement *p)
{
    tll_foreach(grid->kitty_placements, it) {
        if (it->item.z > p->z) {
            tll_insert_before(grid->kitty_placements, it, *p);
            return;
        }
    }
    tll_push_back(grid->kitty_placements, *p);
}

static void
move_cursor_to(struct terminal *term, int row, int col)
{
    term_cursor_to(term, row, col);
}

const char *
kitty_placement_create(struct terminal *term, struct kitty_image *img,
                       uint32_t placement_id, int32_t z,
                       int x_offset, int y_offset,
                       int src_x, int src_y, int src_w, int src_h,
                       int req_cols, int req_rows, bool move_cursor)
{
    struct grid *grid = term->grid;
    const int cw = term->cell_width;
    const int ch = term->cell_height;

    if (cw <= 0 || ch <= 0)
        return "EINVAL:cell size is not known";

    if (src_x < 0 || src_y < 0 || src_x >= img->width || src_y >= img->height)
        return "EINVAL:source rectangle is outside the image";

    if (src_w <= 0 || src_w > img->width - src_x)
        src_w = img->width - src_x;
    if (src_h <= 0 || src_h > img->height - src_y)
        src_h = img->height - src_y;

    x_offset = min(max(x_offset, 0), cw - 1);
    y_offset = min(max(y_offset, 0), ch - 1);

    int cols = 0, rows = 0;
    bool letterbox = false, native = false;

    if (req_cols > 0 && req_rows > 0) {
        cols = req_cols;
        rows = req_rows;
        letterbox = true;
    } else if (req_cols > 0) {
        cols = req_cols;
        const double width_px = (double)cols * cw + x_offset;
        const double height_px = width_px * src_h / (double)src_w;
        rows = (int)((height_px + ch - 1) / ch);
    } else if (req_rows > 0) {
        rows = req_rows;
        const double height_px = (double)rows * ch + y_offset;
        const double width_px = height_px * src_w / (double)src_h;
        cols = (int)((width_px + cw - 1) / cw);
    } else {
        native = true;
        cols = (src_w + x_offset + cw - 1) / cw;
        rows = (src_h + y_offset + ch - 1) / ch;
    }

    cols = min(max(cols, 1), KITTY_MAX_CELLS);
    rows = min(max(rows, 1), KITTY_MAX_CELLS);

    struct coord cursor = grid->cursor.point;

    if (move_cursor) {
        const int occ_rows = min(rows, term->rows);
        const int need = cursor.row + occ_rows - term->rows;

        if (need > 0) {
            term_scroll_partial(
                term, (struct scroll_region){.start = 0, .end = term->rows}, need);
            cursor.row -= need;
        }
    }

    cursor.row = min(cursor.row, term->rows - 1);
    cursor.col = min(cursor.col, term->cols - 1);

    struct kitty_placement p = {
        .image_id = img->id,
        .placement_id = placement_id,
        .z = z,
        .seq = ++term->kitty_graphics.next_placement_seq,
        .row = grid_row_absolute(grid, cursor.row),
        .col = cursor.col,
        .rows = rows,
        .cols = cols,
        .occ_rows = min(rows, term->rows - cursor.row),
        .occ_cols = min(cols, term->cols - cursor.col),
        .letterbox = letterbox,
        .native = native,
        .src_x = src_x,
        .src_y = src_y,
        .src_w = src_w,
        .src_h = src_h,
        .x_offset = x_offset,
        .y_offset = y_offset,
    };

    if (placement_id != 0) {
        tll_foreach(grid->kitty_placements, it) {
            if (it->item.image_id == img->id && it->item.placement_id == placement_id)
                kitty_placement_remove(term, grid, &it->item);
        }
    }

    insert_sorted(grid, &p);
    placement_damage(term, grid, &p);

    if (move_cursor) {
        const int new_row = cursor.row + p.occ_rows - 1;
        const int new_col = min(cursor.col + cols, term->cols - 1);
        move_cursor_to(term, new_row, new_col);
    }

    render_refresh(term);
    return NULL;
}

void
kitty_placement_remove_image(struct terminal *term, uint32_t image_id)
{
    struct grid *grids[2] = {&term->normal, &term->alt};

    for (size_t i = 0; i < 2; i++) {
        tll_foreach(grids[i]->kitty_placements, it) {
            if (it->item.image_id == image_id)
                kitty_placement_remove(term, grids[i], &it->item);
        }
    }
}

void
kitty_placement_mark_image_dirty(struct terminal *term, uint32_t image_id)
{
    struct grid *grids[2] = {&term->normal, &term->alt};

    for (size_t i = 0; i < 2; i++) {
        tll_foreach(grids[i]->kitty_placements, it) {
            if (it->item.image_id == image_id)
                placement_damage(term, grids[i], &it->item);
        }
    }
}

void
kitty_placement_scroll_up(struct terminal *term, struct grid *grid, int rows)
{
    tll_foreach(grid->kitty_placements, it) {
        if (sb_row_of(term, grid, it->item.row) < rows) {
            kitty_placement_free_canvas(&it->item);
            tll_remove(grid->kitty_placements, it);
        }
    }
}

void
kitty_placement_scroll_down(struct terminal *term, struct grid *grid, int rows)
{
    tll_foreach(grid->kitty_placements, it) {
        if (sb_row_end(term, grid, &it->item) >= grid->num_rows - rows) {
            kitty_placement_free_canvas(&it->item);
            tll_remove(grid->kitty_placements, it);
        }
    }
}

void
kitty_placement_erase_screen(struct terminal *term, struct grid *grid)
{
    tll_foreach(grid->kitty_placements, it) {
        if (sb_row_end(term, grid, &it->item) >= grid->num_rows - term->rows)
            kitty_placement_remove(term, grid, &it->item);
    }
}

void
kitty_placement_erase_scrollback(struct terminal *term, struct grid *grid)
{
    tll_foreach(grid->kitty_placements, it) {
        if (sb_row_end(term, grid, &it->item) < grid->num_rows - term->rows)
            kitty_placement_remove(term, grid, &it->item);
    }
}

void
kitty_placement_free_all(struct grid *grid)
{
    tll_foreach(grid->kitty_placements, it) {
        kitty_placement_free_canvas(&it->item);
        tll_remove(grid->kitty_placements, it);
    }
}

void
kitty_placement_erase_all(struct terminal *term, struct grid *grid)
{
    tll_foreach(grid->kitty_placements, it)
        kitty_placement_remove(term, grid, &it->item);
}

static void
ensure_canvas(struct terminal *term, const struct kitty_image *img,
              struct kitty_placement *p)
{
    const int cw = term->cell_width;
    const int ch = term->cell_height;
    const struct kitty_frame *frame = &img->frames[img->current_frame];

    if (p->canvas != NULL &&
        p->canvas_cell_width == cw && p->canvas_cell_height == ch &&
        p->canvas_revision == img->revision &&
        p->canvas_frame == img->current_frame)
    {
        return;
    }

    kitty_placement_free_canvas(p);

    const int dest_w = max(1, p->cols * cw - p->x_offset);
    const int dest_h = max(1, p->rows * ch - p->y_offset);
    const int visible_w = max(1, min(dest_w, p->occ_cols * cw - p->x_offset));
    const int visible_h = max(1, min(dest_h, p->occ_rows * ch - p->y_offset));

    int fx = 0, fy = 0, fw = dest_w, fh = dest_h;

    if (p->letterbox) {
        const double s = min((double)dest_w / p->src_w, (double)dest_h / p->src_h);
        fw = min(dest_w, max(1, (int)lround(p->src_w * s)));
        fh = min(dest_h, max(1, (int)lround(p->src_h * s)));
        fx = (dest_w - fw) / 2;
        fy = (dest_h - fh) / 2;
    } else if (p->native) {
        fw = min(dest_w, p->src_w);
        fh = min(dest_h, p->src_h);
    }

    p->canvas_data = xcalloc((size_t)visible_w * visible_h, sizeof(uint32_t));
    p->canvas = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, visible_w, visible_h, p->canvas_data, visible_w * 4);

    pixman_image_t *src = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, p->src_w, p->src_h,
        frame->data + (size_t)p->src_y * img->width + p->src_x,
        img->width * 4);

    if (fw == p->src_w && fh == p->src_h) {
        pixman_image_composite32(
            PIXMAN_OP_SRC, src, NULL, p->canvas,
            0, 0, 0, 0, fx, fy, fw, fh);
    } else {
        struct pixman_f_transform ft;
        struct pixman_transform t;
        pixman_f_transform_init_scale(&ft, (double)p->src_w / fw, (double)p->src_h / fh);
        pixman_transform_from_pixman_f_transform(&t, &ft);
        pixman_image_set_transform(src, &t);
        pixman_image_set_filter(src, PIXMAN_FILTER_GOOD, NULL, 0);

        pixman_image_composite32(
            PIXMAN_OP_SRC, src, NULL, p->canvas,
            0, 0, 0, 0, fx, fy, fw, fh);

        pixman_image_set_transform(src, NULL);
    }

    pixman_image_unref(src);

    p->canvas_w = visible_w;
    p->canvas_h = visible_h;
    p->canvas_cell_width = cw;
    p->canvas_cell_height = ch;
    p->canvas_revision = img->revision;
    p->canvas_frame = img->current_frame;
}

void
kitty_placement_prepare(struct terminal *term)
{
    struct grid *grid = term->grid;

    tll_foreach(grid->kitty_placements, it) {
        struct kitty_placement *p = &it->item;
        struct kitty_image *img = kitty_image_find(term, p->image_id);

        if (img == NULL) {
            kitty_placement_remove(term, grid, &it->item);
            continue;
        }

        const int sb_top = sb_row_of(term, grid, p->row);
        const int view_sb = sb_row_of(term, grid, grid->view);
        const int rel_top = sb_top - view_sb;

        if (rel_top + p->occ_rows <= 0 || rel_top >= term->rows)
            continue;

        ensure_canvas(term, img, p);
    }

    kitty_graphics_sweep(term);
}

size_t
kitty_placement_canvas_bytes(struct terminal *term)
{
    size_t total = 0;
    struct grid *grids[2] = {&term->normal, &term->alt};

    for (size_t i = 0; i < 2; i++) {
        tll_foreach(grids[i]->kitty_placements, it) {
            if (it->item.canvas != NULL) {
                total += (size_t)it->item.canvas_w * it->item.canvas_h *
                    sizeof(uint32_t);
            }
        }
    }

    return total;
}

bool
kitty_placement_has_under(const struct terminal *term)
{
    const struct grid *grid = term->grid;

    tll_foreach(grid->kitty_placements, it)
        return it->item.z < 0;

    return false;
}

static void
composite_canvas(struct terminal *term, pixman_image_t *pix,
                 pixman_region32_t *damage, const struct kitty_placement *p,
                 int ox, int oy, int clip_w, int clip_h,
                 int x0, int y0, int x1, int y1)
{
    x0 = max(x0, ox);
    y0 = max(y0, oy);
    x1 = min(min(x1, ox + clip_w), term->width);
    y1 = min(min(y1, oy + clip_h), term->height);

    if (x1 <= x0 || y1 <= y0)
        return;

    pixman_image_composite32(
        PIXMAN_OP_OVER, p->canvas, NULL, pix,
        x0 - ox, y0 - oy, 0, 0, x0, y0, x1 - x0, y1 - y0);

    if (damage != NULL)
        pixman_region32_union_rect(damage, damage, x0, y0, x1 - x0, y1 - y0);
}

static void
placement_origin(const struct terminal *term, const struct grid *grid,
                 const struct kitty_placement *p, int *ox, int *oy,
                 int *clip_w, int *clip_h)
{
    const int view_sb = sb_row_of(term, grid, grid->view);
    const int rel_top = sb_row_of(term, grid, p->row) - view_sb;

    *ox = term->margins.left + p->col * term->cell_width + p->x_offset;
    *oy = term->margins.top + rel_top * term->cell_height + p->y_offset;
    *clip_w = p->occ_cols * term->cell_width - p->x_offset;
    *clip_h = p->occ_rows * term->cell_height - p->y_offset;
}

void
kitty_placement_render_under(struct terminal *term, pixman_image_t *pix,
                             pixman_region32_t *damage, int view_row,
                             int col, int cols, bool default_bg)
{
    const struct grid *grid = term->grid;
    const int cw = term->cell_width;
    const int ch = term->cell_height;

    const int x0 = term->margins.left + col * cw;
    const int y0 = term->margins.top + view_row * ch;

    tll_foreach(grid->kitty_placements, it) {
        const struct kitty_placement *p = &it->item;

        if (p->z >= 0)
            break;

        if (p->canvas == NULL)
            continue;

        if (!default_bg && p->z < INT32_MIN / 2)
            continue;

        const int sb_top = sb_row_of(term, grid, p->row);
        const int view_sb = sb_row_of(term, grid, grid->view);
        const int rel_top = sb_top - view_sb;

        if (view_row < rel_top || view_row >= rel_top + p->occ_rows)
            continue;
        if (col < p->col || col >= p->col + p->occ_cols)
            continue;

        int ox, oy, clip_w, clip_h;
        placement_origin(term, grid, p, &ox, &oy, &clip_w, &clip_h);

        composite_canvas(
            term, pix, damage, p, ox, oy, clip_w, clip_h,
            x0, y0, x0 + cols * cw, y0 + ch);
    }
}

void
kitty_placement_render_over(struct terminal *term, pixman_image_t *pix,
                            pixman_region32_t *damage, int view_row)
{
    const struct grid *grid = term->grid;
    const int ch = term->cell_height;

    const int y0 = term->margins.top + view_row * ch;

    tll_foreach(grid->kitty_placements, it) {
        const struct kitty_placement *p = &it->item;

        if (p->z < 0)
            continue;

        if (p->canvas == NULL)
            continue;

        const int sb_top = sb_row_of(term, grid, p->row);
        const int view_sb = sb_row_of(term, grid, grid->view);
        const int rel_top = sb_top - view_sb;

        if (view_row < rel_top || view_row >= rel_top + p->occ_rows)
            continue;

        int ox, oy, clip_w, clip_h;
        placement_origin(term, grid, p, &ox, &oy, &clip_w, &clip_h);

        composite_canvas(
            term, pix, damage, p, ox, oy, clip_w, clip_h,
            0, y0, term->width, y0 + ch);
    }
}
