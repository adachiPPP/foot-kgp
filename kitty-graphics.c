
#include "kitty-graphics.h"
#include "kitty-placement.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/timerfd.h>

#include <pixman.h>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#if defined(HAVE_LIBPNG)
#include <png.h>
#endif

#if defined(HAVE_ZLIB)
#include <zlib.h>
#endif

#define LOG_MODULE "kitty-graphics"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "grid.h"
#include "macros.h"
#include "render.h"
#include "util.h"
#include "xmalloc.h"

#define KITTY_MAX_DIMENSION 10000u
#define KITTY_STORAGE_QUOTA (64u * 1024u * 1024u)
#define KITTY_MAX_PAYLOAD (256u * 1024u * 1024u)
#define KITTY_DEFAULT_FRAME_GAP_MS 40

struct keys {
    bool set[128];
    int64_t value[128];
};

struct pending {
    struct keys keys;
    char *payload;
    size_t length;
    size_t capacity;
};

struct pixels {
    uint32_t *data;
    uint32_t width;
    uint32_t height;
};

static int64_t
parse_value(const char *v, size_t len)
{
    if (len == 0)
        return 0;

    size_t i = 0;
    bool negative = false;
    if (v[0] == '-' || v[0] == '+') {
        negative = v[0] == '-';
        i = 1;
    }

    if (i < len && isdigit((unsigned char)v[i])) {
        int64_t n = 0;
        for (; i < len && isdigit((unsigned char)v[i]); i++) {
            if (n < INT32_MAX * (int64_t)10)
                n = n * 10 + (v[i] - '0');
        }
        return negative ? -n : n;
    }

    return (unsigned char)v[0];
}

static void
parse_keys(const char *s, size_t len, struct keys *k)
{
    size_t i = 0;
    while (i < len) {
        size_t end = i;
        while (end < len && s[end] != ',')
            end++;

        if (end - i >= 3 && s[i + 1] == '=' && (unsigned char)s[i] < 128) {
            const unsigned char key = s[i];
            k->set[key] = true;
            k->value[key] = parse_value(&s[i + 2], end - i - 2);
        }

        i = end + 1;
    }
}

static bool
has_key(const struct keys *k, char key)
{
    return k->set[(unsigned char)key];
}

static int64_t
num_key(const struct keys *k, char key, int64_t def)
{
    return has_key(k, key) ? k->value[(unsigned char)key] : def;
}

static char
chr_key(const struct keys *k, char key, char def)
{
    return has_key(k, key) ? (char)k->value[(unsigned char)key] : def;
}

static void
reply(struct terminal *term, const struct keys *k, bool ok, const char *msg,
      uint32_t client_id, uint32_t number, uint32_t placement_id)
{
    if (client_id == 0 && number == 0)
        return;

    const int64_t quiet = num_key(k, 'q', 0);
    if (ok ? quiet >= 1 : quiet >= 2)
        return;

    char buf[512];
    int n = snprintf(buf, sizeof(buf), "\033_Gi=%u", client_id);

    if (number != 0)
        n += snprintf(&buf[n], sizeof(buf) - n, ",I=%u", number);
    if (placement_id != 0)
        n += snprintf(&buf[n], sizeof(buf) - n, ",p=%u", placement_id);

    n += snprintf(&buf[n], sizeof(buf) - n, ";%s\033\\", msg);
    term_to_slave(term, buf, n);
}

enum { B64_IGNORE = 0xfe, B64_PAD = 0xfd, B64_INVALID = 0xff };

static uint8_t b64_table[256];

static void
init_base64_table(void)
{
    static bool initialized = false;
    if (initialized)
        return;

    memset(b64_table, B64_INVALID, sizeof(b64_table));
    const char *alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (unsigned i = 0; i < 64; i++)
        b64_table[(unsigned char)alphabet[i]] = i;

    b64_table[(unsigned char)' '] = B64_IGNORE;
    b64_table[(unsigned char)'\t'] = B64_IGNORE;
    b64_table[(unsigned char)'\r'] = B64_IGNORE;
    b64_table[(unsigned char)'\n'] = B64_IGNORE;
    b64_table[(unsigned char)'='] = B64_PAD;

    initialized = true;
}

static uint8_t *
base64_decode_lenient(const char *s, size_t len, size_t *out_len)
{
    init_base64_table();

    uint8_t *out = malloc(len / 4 * 3 + 3);
    if (out == NULL)
        return NULL;

    size_t n = 0;
    uint32_t acc = 0;
    int bits = 0;

    for (size_t i = 0; i < len; i++) {
        const uint8_t v = b64_table[(unsigned char)s[i]];

        if (v < 64) {
            acc = acc << 6 | v;
            if (++bits == 4) {
                out[n++] = acc >> 16;
                out[n++] = (acc >> 8) & 0xff;
                out[n++] = acc & 0xff;
                acc = 0;
                bits = 0;
            }
        } else if (v == B64_PAD) {
            break;
        } else if (v == B64_INVALID) {
            free(out);
            return NULL;
        }
    }

    if (bits == 2) {
        out[n++] = (acc >> 4) & 0xff;
    } else if (bits == 3) {
        out[n++] = (acc >> 10) & 0xff;
        out[n++] = (acc >> 2) & 0xff;
    }

    *out_len = n;
    return out;
}

static inline uint32_t
mul8(uint32_t c, uint32_t a)
{
    const uint32_t t = c * a + 128;
    return (t + (t >> 8)) >> 8;
}

static inline uint32_t
premultiply(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    if (a == 255)
        return 0xff000000u | r << 16 | g << 8 | b;
    if (a == 0)
        return 0;

    return a << 24 | mul8(r, a) << 16 | mul8(g, a) << 8 | mul8(b, a);
}

static void
premultiply_rgba_in_place(uint8_t *buf, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        const uint8_t *s = &buf[i * 4];
        const uint32_t px = premultiply(s[0], s[1], s[2], s[3]);
        memcpy(&buf[i * 4], &px, sizeof(px));
    }
}

static bool
is_temp_file(const char *path)
{
    if (strstr(path, "tty-graphics-protocol") == NULL)
        return false;

    if (strncmp(path, "/tmp/", 5) == 0 || strncmp(path, "/dev/shm/", 9) == 0)
        return true;

    const char *tmpdir = getenv("TMPDIR");
    return tmpdir != NULL && tmpdir[0] != '\0' &&
        strncmp(path, tmpdir, strlen(tmpdir)) == 0;
}

static const char *
read_medium(char medium, const char *name, uint64_t size, uint64_t offset,
            uint8_t **out, size_t *out_len)
{
    static const char error[] = "EBADF:Failed to read image file";

    int fd;
    if (medium == 's')
        fd = shm_open(name, O_RDONLY, 0);
    else
        fd = open(name, O_RDONLY | O_CLOEXEC | O_NONBLOCK);

    if (fd < 0) {
        LOG_DBG("failed to open image %s: %s", name, strerror(errno));
        return error;
    }

    const char *result = NULL;
    struct stat st;

    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        LOG_WARN("image file is not a regular file: %s", name);
        result = error;
        goto done;
    }

    const uint64_t file_size = (uint64_t)st.st_size;
    const uint64_t available = file_size > offset ? file_size - offset : 0;
    if (size == 0 || size > available)
        size = available;

    if (size > KITTY_MAX_PAYLOAD) {
        result = "EFBIG:Image data is too large";
        goto done;
    }

    uint8_t *buf = malloc(size ? size : 1);
    if (buf == NULL) {
        result = "ENOMEM:Out of memory";
        goto done;
    }

    size_t done_bytes = 0;
    while (done_bytes < size) {
        const ssize_t n = pread(fd, buf + done_bytes, size - done_bytes,
                                offset + done_bytes);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        done_bytes += n;
    }

    if (done_bytes != size) {
        free(buf);
        result = error;
        goto done;
    }

    *out = buf;
    *out_len = size;

done:
    close(fd);

    if (medium == 's')
        shm_unlink(name);
    else if (medium == 't' && is_temp_file(name))
        unlink(name);

    return result;
}

static uint8_t *
inflate_zlib(const uint8_t *in, size_t in_len, size_t *out_len)
{
#if defined(HAVE_ZLIB)
    z_stream z = {0};
    if (inflateInit(&z) != Z_OK)
        return NULL;

    size_t capacity = in_len * 4 + 1024;
    uint8_t *out = malloc(capacity);
    if (out == NULL) {
        inflateEnd(&z);
        return NULL;
    }

    z.next_in = (Bytef *)in;
    z.avail_in = in_len;

    int ret;
    do {
        if (z.total_out == capacity) {
            if (capacity >= KITTY_MAX_PAYLOAD) {
                free(out);
                inflateEnd(&z);
                return NULL;
            }
            capacity *= 2;
            uint8_t *grown = realloc(out, capacity);
            if (grown == NULL) {
                free(out);
                inflateEnd(&z);
                return NULL;
            }
            out = grown;
        }

        z.next_out = out + z.total_out;
        z.avail_out = capacity - z.total_out;
        ret = inflate(&z, Z_NO_FLUSH);
    } while (ret == Z_OK);

    const bool ok = ret == Z_STREAM_END;
    *out_len = z.total_out;
    inflateEnd(&z);

    if (!ok) {
        free(out);
        return NULL;
    }
    return out;
#else
    (void)in;
    (void)in_len;
    (void)out_len;
    return NULL;
#endif
}

static const char *
decode_pixels(const struct keys *k, uint8_t *raw, size_t raw_len,
              struct pixels *out)
{
    const char *err = NULL;

    const int64_t format = num_key(k, 'f', 32);
    const uint64_t width = (uint64_t)num_key(k, 's', 0);
    const uint64_t height = (uint64_t)num_key(k, 'v', 0);

    if (format == 100) {
#if defined(HAVE_LIBPNG)
        png_image image;
        memset(&image, 0, sizeof(image));
        image.version = PNG_IMAGE_VERSION;

        if (!png_image_begin_read_from_memory(&image, raw, raw_len)) {
            free(raw);
            return "EINVAL:invalid PNG data";
        }

        if (image.width == 0 || image.height == 0 ||
            image.width > KITTY_MAX_DIMENSION || image.height > KITTY_MAX_DIMENSION)
        {
            png_image_free(&image);
            free(raw);
            return "EINVAL:image dimensions are out of range";
        }

        image.format = PNG_FORMAT_RGBA;
        uint8_t *rgba = malloc(PNG_IMAGE_SIZE(image));
        if (rgba == NULL) {
            png_image_free(&image);
            free(raw);
            return "ENOMEM:Out of memory";
        }

        if (!png_image_finish_read(&image, NULL, rgba, 0, NULL)) {
            free(rgba);
            png_image_free(&image);
            free(raw);
            return "EINVAL:failed to decode PNG data";
        }

        out->width = image.width;
        out->height = image.height;
        png_image_free(&image);
        free(raw);

        premultiply_rgba_in_place(rgba, (size_t)out->width * out->height);
        out->data = (uint32_t *)rgba;
        return NULL;
#else
        free(raw);
        return "ENOTSUP:PNG support is not available";
#endif
    }

    if (format != 24 && format != 32) {
        free(raw);
        if (format == 8 || format == 16)
            return "ENOTSUP:indexed colors are not supported";
        return "EINVAL:unknown pixel format";
    }

    if (width == 0 || height == 0) {
        free(raw);
        return "EINVAL:image dimensions are missing";
    }

    if (width > KITTY_MAX_DIMENSION || height > KITTY_MAX_DIMENSION) {
        free(raw);
        return "EINVAL:image dimensions are out of range";
    }

    const size_t bpp = format == 24 ? 3 : 4;
    const size_t count = (size_t)width * height;

    if (raw_len < count * bpp) {
        free(raw);
        return "ENODATA:Insufficient image data";
    }

    if (format == 32) {
        premultiply_rgba_in_place(raw, count);
        out->data = (uint32_t *)raw;
    } else {
        uint32_t *px = malloc(count * 4);
        if (px == NULL) {
            free(raw);
            return "ENOMEM:Out of memory";
        }

        for (size_t i = 0; i < count; i++) {
            const uint8_t *s = &raw[i * 3];
            px[i] = 0xff000000u | (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2];
        }
        free(raw);
        out->data = px;
    }

    out->width = width;
    out->height = height;
    return err;
}

static const char *
load_pixels(const struct keys *k, const char *payload, size_t payload_len,
            struct pixels *out)
{
    const char medium = chr_key(k, 't', 'd');
    const char compression = chr_key(k, 'o', 0);
    const uint64_t size = (uint64_t)num_key(k, 'S', 0);
    const uint64_t offset = (uint64_t)num_key(k, 'O', 0);

    uint8_t *raw = NULL;
    size_t raw_len = 0;

    if (medium == 'd') {
        raw = base64_decode_lenient(payload, payload_len, &raw_len);
        if (raw == NULL)
            return "EINVAL:invalid base64 data";
    } else if (medium == 'f' || medium == 't' || medium == 's') {
        if (payload_len == 0 || payload_len > 4096)
            return "EINVAL:invalid file name";

        size_t name_len;
        char *name_raw = (char *)base64_decode_lenient(payload, payload_len, &name_len);
        if (name_raw == NULL)
            return "EINVAL:invalid file name";

        char *name = xmalloc(name_len + 1);
        memcpy(name, name_raw, name_len);
        name[name_len] = '\0';
        free(name_raw);

        const char *err = read_medium(medium, name, size, offset, &raw, &raw_len);
        free(name);

        if (err != NULL)
            return err;
    } else
        return "EINVAL:unknown transmission medium";

    if (compression == 'z') {
        size_t inflated_len;
        uint8_t *inflated = inflate_zlib(raw, raw_len, &inflated_len);
        free(raw);

        if (inflated == NULL)
            return "EINVAL:failed to decompress image data";

        raw = inflated;
        raw_len = inflated_len;
    } else if (compression != 0)
        return "EINVAL:unknown compression";

    return decode_pixels(k, raw, raw_len, out);
}

static struct kitty_image *
find_by_client_id(struct terminal *term, uint32_t client_id)
{
    if (client_id == 0)
        return NULL;

    tll_foreach(term->kitty_graphics.images, it) {
        if (it->item.client_id == client_id)
            return &it->item;
    }
    return NULL;
}

static struct kitty_image *
find_newest_by_number(struct terminal *term, uint32_t number)
{
    struct kitty_image *ans = NULL;

    tll_foreach(term->kitty_graphics.images, it) {
        if (it->item.number == number && (ans == NULL || it->item.id > ans->id))
            ans = &it->item;
    }
    return ans;
}

static bool
image_has_placements(struct terminal *term, uint32_t image_id)
{
    struct grid *grids[2] = {&term->normal, &term->alt};

    for (size_t g = 0; g < 2; g++) {
        tll_foreach(grids[g]->kitty_placements, it) {
            if (it->item.image_id == image_id)
                return true;
        }
    }
    return false;
}

static void
image_free_frames(struct kitty_image *img)
{
    for (size_t i = 0; i < img->frame_count; i++)
        free(img->frames[i].data);
    free(img->frames);
    img->frames = NULL;
    img->frame_count = 0;
}

static size_t
image_bytes(const struct kitty_image *img)
{
    return (size_t)img->width * img->height * 4 * img->frame_count;
}

static void
image_remove(struct terminal *term, uint32_t image_id)
{
    kitty_placement_remove_image(term, image_id);

    tll_foreach(term->kitty_graphics.images, it) {
        if (it->item.id != image_id)
            continue;

        term->kitty_graphics.bytes -= min(term->kitty_graphics.bytes, image_bytes(&it->item));
        image_free_frames(&it->item);
        tll_remove(term->kitty_graphics.images, it);
        return;
    }
}

static bool
make_room(struct terminal *term, size_t bytes)
{
    while (term->kitty_graphics.bytes + kitty_placement_canvas_bytes(term) + bytes >
           KITTY_STORAGE_QUOTA)
    {
        struct kitty_image *victim = NULL;

        tll_foreach(term->kitty_graphics.images, it) {
            if (image_has_placements(term, it->item.id))
                continue;
            if (victim == NULL || it->item.atime < victim->atime)
                victim = &it->item;
        }

        if (victim == NULL) {
            tll_foreach(term->kitty_graphics.images, it) {
                if (victim == NULL || it->item.atime < victim->atime)
                    victim = &it->item;
            }
        }

        if (victim == NULL)
            return true;

        image_remove(term, victim->id);
    }
    return true;
}

static struct kitty_image *
image_add(struct terminal *term, uint32_t client_id, uint32_t number,
          struct pixels *px)
{
    const size_t bytes = (size_t)px->width * px->height * 4;
    if (!make_room(term, bytes))
        return NULL;

    struct kitty_image img = {
        .id = ++term->kitty_graphics.next_internal_id,
        .client_id = client_id,
        .number = number,
        .width = px->width,
        .height = px->height,
        .atime = ++term->kitty_graphics.atime,
        .revision = 1,
        .frames = xcalloc(1, sizeof(struct kitty_frame)),
        .frame_count = 1,
        .current_frame = 0,
        .anim_state = KITTY_ANIM_STOPPED,
        .loops_left = -1,
    };

    img.frames[0] = (struct kitty_frame){.data = px->data, .gap = 0};
    px->data = NULL;

    tll_push_back(term->kitty_graphics.images, img);
    term->kitty_graphics.bytes += bytes;

    return &tll_back(term->kitty_graphics.images);
}

static uint32_t
next_free_client_id(struct terminal *term)
{
    for (uint32_t id = 1; ; id++) {
        if (find_by_client_id(term, id) == NULL)
            return id;
    }
}

static void
blit(uint32_t *dst, int dst_w, int dst_h, const uint32_t *src, int src_w,
     int src_h, int x, int y, bool overwrite)
{
    pixman_image_t *d = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, dst_w, dst_h, dst, dst_w * 4);
    pixman_image_t *s = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, src_w, src_h, (uint32_t *)src, src_w * 4);

    pixman_image_composite32(
        overwrite ? PIXMAN_OP_SRC : PIXMAN_OP_OVER, s, NULL, d,
        0, 0, 0, 0, x, y, src_w, src_h);

    pixman_image_unref(s);
    pixman_image_unref(d);
}

static uint32_t
rgba_color_to_premultiplied(uint32_t c)
{
    return premultiply((c >> 24) & 0xff, (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff);
}

static uint64_t
now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static uint64_t
frame_gap_ns(const struct kitty_frame *f)
{
    const int64_t ms = f->gap == 0 ? KITTY_DEFAULT_FRAME_GAP_MS : f->gap;
    return ms > 0 ? (uint64_t)ms * 1000000ull : 0;
}

static bool fdm_kitty_animation(struct fdm *fdm, int fd, int events, void *data);

static bool
ensure_timer(struct terminal *term)
{
    struct kitty_graphics *g = &term->kitty_graphics;
    if (g->anim_timer_fd >= 0)
        return true;

    const int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (fd < 0)
        return false;

    if (!fdm_add(term->fdm, fd, EPOLLIN, &fdm_kitty_animation, term)) {
        close(fd);
        return false;
    }

    g->anim_timer_fd = fd;
    return true;
}

static void
arm_timer(struct terminal *term, uint64_t at_ns)
{
    if (!ensure_timer(term))
        return;

    const struct itimerspec spec = {
        .it_value = {
            .tv_sec = at_ns / 1000000000ull,
            .tv_nsec = at_ns % 1000000000ull,
        },
    };
    timerfd_settime(term->kitty_graphics.anim_timer_fd, TFD_TIMER_ABSTIME, &spec, NULL);
}

static void
disarm_timer(struct terminal *term)
{
    if (term->kitty_graphics.anim_timer_fd < 0)
        return;

    const struct itimerspec spec = {0};
    timerfd_settime(term->kitty_graphics.anim_timer_fd, 0, &spec, NULL);
}

static void
animation_schedule(struct terminal *term)
{
    uint64_t next = UINT64_MAX;

    tll_foreach(term->kitty_graphics.images, it) {
        const struct kitty_image *img = &it->item;
        if (img->anim_state == KITTY_ANIM_RUNNING && img->frame_count > 1)
            next = min(next, img->next_frame_ns);
    }

    if (next == UINT64_MAX)
        disarm_timer(term);
    else
        arm_timer(term, next);
}

static void
advance_frame(struct kitty_image *img)
{
    if (img->current_frame + 1 < img->frame_count) {
        img->current_frame++;
        return;
    }

    if (img->anim_state == KITTY_ANIM_WAIT)
        return;

    if (img->loops_left == 0) {
        img->anim_state = KITTY_ANIM_STOPPED;
        return;
    }

    if (img->loops_left > 0)
        img->loops_left--;

    img->current_frame = 0;
}

static bool
fdm_kitty_animation(struct fdm *fdm, int fd, int events, void *data)
{
    struct terminal *term = data;

    uint64_t expirations;
    if (read(fd, &expirations, sizeof(expirations)) < 0 && errno != EAGAIN)
        LOG_WARN("failed to read animation timer: %s", strerror(errno));

    const uint64_t now = now_ns();
    bool changed = false;

    tll_foreach(term->kitty_graphics.images, it) {
        struct kitty_image *img = &it->item;

        if (img->anim_state != KITTY_ANIM_RUNNING || img->frame_count < 2)
            continue;
        if (img->next_frame_ns > now)
            continue;

        for (size_t guard = 0; ; guard++) {
            advance_frame(img);
            changed = true;

            if (img->anim_state != KITTY_ANIM_RUNNING)
                break;

            const struct kitty_frame *f = &img->frames[img->current_frame];
            if (f->gap >= 0 || guard >= img->frame_count) {
                img->next_frame_ns = now + frame_gap_ns(f);
                break;
            }
        }

        kitty_placement_mark_image_dirty(term, img->id);
    }

    if (changed)
        render_refresh(term);

    animation_schedule(term);
    return true;
}

static void
transmit_cmd(struct terminal *term, const struct keys *k, uint32_t client_id,
             uint32_t number, uint32_t placement_id, const char *payload,
             size_t payload_len, bool display)
{
    struct pixels px = {0};
    const char *err = load_pixels(k, payload, payload_len, &px);
    if (err != NULL) {
        reply(term, k, false, err, client_id, number, placement_id);
        return;
    }

    if (client_id != 0) {
        struct kitty_image *old = find_by_client_id(term, client_id);
        if (old != NULL)
            image_remove(term, old->id);
    }

    uint32_t assigned = client_id;
    if (assigned == 0 && number != 0)
        assigned = next_free_client_id(term);

    struct kitty_image *img = image_add(term, assigned, number, &px);
    if (img == NULL) {
        free(px.data);
        reply(term, k, false, "ENOMEM:Insufficient storage quota", assigned, number, placement_id);
        return;
    }

    if (display) {
        const int64_t cols = num_key(k, 'c', 0);
        const int64_t rows = num_key(k, 'r', 0);
        err = kitty_placement_create(
            term, img, placement_id, num_key(k, 'z', 0),
            num_key(k, 'X', 0), num_key(k, 'Y', 0),
            num_key(k, 'x', 0), num_key(k, 'y', 0),
            num_key(k, 'w', 0), num_key(k, 'h', 0),
            cols, rows, num_key(k, 'C', 0) != 1);

        if (err != NULL) {
            reply(term, k, false, err, assigned, number, placement_id);
            return;
        }
    }

    reply(term, k, true, "OK", assigned, number, placement_id);
}

static void
query_cmd(struct terminal *term, const struct keys *k, const char *payload,
          size_t payload_len)
{
    const uint32_t client_id = num_key(k, 'i', 0);
    const uint32_t number = num_key(k, 'I', 0);

    if (client_id == 0) {
        reply(term, k, false, "EINVAL:query requires an image id", 0, number, 0);
        return;
    }

    struct pixels px = {0};
    const char *err = load_pixels(k, payload, payload_len, &px);
    free(px.data);

    if (err != NULL) {
        reply(term, k, false, err, client_id, number, 0);
        return;
    }

    reply(term, k, true, "OK", client_id, number, 0);
}

static void
place_cmd(struct terminal *term, const struct keys *k)
{
    const uint32_t client_id = num_key(k, 'i', 0);
    const uint32_t number = num_key(k, 'I', 0);
    const uint32_t placement_id = num_key(k, 'p', 0);

    struct kitty_image *img = client_id != 0
        ? find_by_client_id(term, client_id)
        : find_newest_by_number(term, number);

    if (img == NULL) {
        reply(term, k, false, "ENOENT:Put command refers to non-existent image",
              client_id, number, placement_id);
        return;
    }

    const char *err = kitty_placement_create(
        term, img, placement_id, num_key(k, 'z', 0),
        num_key(k, 'X', 0), num_key(k, 'Y', 0),
        num_key(k, 'x', 0), num_key(k, 'y', 0),
        num_key(k, 'w', 0), num_key(k, 'h', 0),
        num_key(k, 'c', 0), num_key(k, 'r', 0), num_key(k, 'C', 0) != 1);

    reply(term, k, err == NULL, err != NULL ? err : "OK",
          img->client_id, number, placement_id);
}

static void
frame_cmd(struct terminal *term, const struct keys *k, const char *payload,
          size_t payload_len)
{
    const uint32_t client_id = num_key(k, 'i', 0);
    const uint32_t number = num_key(k, 'I', 0);

    struct kitty_image *img = client_id != 0
        ? find_by_client_id(term, client_id)
        : find_newest_by_number(term, number);

    if (img == NULL) {
        reply(term, k, false, "ENOENT:Frame refers to non-existent image",
              client_id, number, 0);
        return;
    }

    struct pixels px = {0};
    const char *err = load_pixels(k, payload, payload_len, &px);
    if (err != NULL) {
        reply(term, k, false, err, img->client_id, number, 0);
        return;
    }

    const int x = num_key(k, 'x', 0);
    const int y = num_key(k, 'y', 0);
    const int64_t base = num_key(k, 'c', 0);
    const int64_t edit = num_key(k, 'r', 0);

    if (x < 0 || y < 0 || x + (int)px.width > img->width || y + (int)px.height > img->height) {
        free(px.data);
        reply(term, k, false, "EINVAL:frame rectangle is outside the image",
              img->client_id, number, 0);
        return;
    }

    if (edit != 0 && (edit < 1 || edit > (int64_t)img->frame_count)) {
        free(px.data);
        reply(term, k, false, "ENOENT:frame to edit does not exist", img->client_id, number, 0);
        return;
    }

    if (base != 0 && (base < 1 || base > (int64_t)img->frame_count)) {
        free(px.data);
        reply(term, k, false, "ENOENT:base frame does not exist", img->client_id, number, 0);
        return;
    }

    const size_t pixel_count = (size_t)img->width * img->height;
    const size_t bytes = pixel_count * 4;
    uint32_t *canvas;

    if (edit == 0 && !make_room(term, bytes)) {
        free(px.data);
        reply(term, k, false, "ENOMEM:Insufficient storage quota", img->client_id, number, 0);
        return;
    }

    canvas = xmalloc(bytes);

    if (edit != 0)
        memcpy(canvas, img->frames[edit - 1].data, bytes);
    else if (base != 0)
        memcpy(canvas, img->frames[base - 1].data, bytes);
    else {
        const uint32_t fill = rgba_color_to_premultiplied(
            (uint32_t)num_key(k, 'Y', 0));
        for (size_t i = 0; i < pixel_count; i++)
            canvas[i] = fill;
    }

    blit(canvas, img->width, img->height, px.data, px.width, px.height,
         x, y, num_key(k, 'X', 0) == 1);
    free(px.data);

    const int64_t gap = num_key(k, 'z', 0);

    if (edit != 0) {
        struct kitty_frame *f = &img->frames[edit - 1];
        free(f->data);
        f->data = canvas;
        if (gap != 0)
            f->gap = gap;
    } else {
        img->frames = xrealloc(img->frames, (img->frame_count + 1) * sizeof(struct kitty_frame));
        img->frames[img->frame_count++] = (struct kitty_frame){
            .data = canvas,
            .gap = gap != 0 ? gap : KITTY_DEFAULT_FRAME_GAP_MS,
        };
        term->kitty_graphics.bytes += bytes;
    }

    img->revision++;
    img->atime = ++term->kitty_graphics.atime;
    kitty_placement_mark_image_dirty(term, img->id);
    render_refresh(term);

    reply(term, k, true, "OK", img->client_id, number, 0);
}

static void
animation_cmd(struct terminal *term, const struct keys *k)
{
    const uint32_t client_id = num_key(k, 'i', 0);
    const uint32_t number = num_key(k, 'I', 0);

    struct kitty_image *img = client_id != 0
        ? find_by_client_id(term, client_id)
        : find_newest_by_number(term, number);

    if (img == NULL) {
        reply(term, k, false, "ENOENT:Animation refers to non-existent image",
              client_id, number, 0);
        return;
    }

    const int64_t frame = num_key(k, 'r', 0);
    const int64_t gap = num_key(k, 'z', 0);
    if (frame != 0) {
        if (frame < 1 || frame > (int64_t)img->frame_count) {
            reply(term, k, false, "ENOENT:frame does not exist", img->client_id, number, 0);
            return;
        }
        if (gap != 0)
            img->frames[frame - 1].gap = gap;
    }

    const int64_t current = num_key(k, 'c', 0);
    if (current != 0) {
        if (current < 1 || current > (int64_t)img->frame_count) {
            reply(term, k, false, "ENOENT:frame does not exist", img->client_id, number, 0);
            return;
        }
        img->current_frame = current - 1;
    }

    const int64_t loops = num_key(k, 'v', 0);
    if (loops == 1)
        img->loops_left = -1;
    else if (loops > 1)
        img->loops_left = min(loops - 1, INT32_MAX);

    if (has_key(k, 's')) {
        switch (num_key(k, 's', 0)) {
        case 1:
            img->anim_state = KITTY_ANIM_STOPPED;
            img->loops_left = -1;
            break;

        case 2:
            img->anim_state = KITTY_ANIM_WAIT;
            break;

        case 3:
            img->anim_state = KITTY_ANIM_RUNNING;
            img->next_frame_ns = now_ns() + frame_gap_ns(&img->frames[img->current_frame]);
            break;

        default:
            break;
        }
    }

    if (img->anim_state == KITTY_ANIM_WAIT && img->current_frame + 1 < img->frame_count)
        img->anim_state = KITTY_ANIM_RUNNING;

    kitty_placement_mark_image_dirty(term, img->id);
    render_refresh(term);
    animation_schedule(term);

    reply(term, k, true, "OK", img->client_id, number, 0);
}

static void
compose_cmd(struct terminal *term, const struct keys *k)
{
    const uint32_t client_id = num_key(k, 'i', 0);
    const uint32_t number = num_key(k, 'I', 0);

    struct kitty_image *img = client_id != 0
        ? find_by_client_id(term, client_id)
        : find_newest_by_number(term, number);

    if (img == NULL) {
        reply(term, k, false, "ENOENT:Compose refers to non-existent image",
              client_id, number, 0);
        return;
    }

    const int64_t dst = num_key(k, 'c', 0);
    const int64_t src = num_key(k, 'r', 0);
    if (dst < 1 || dst > (int64_t)img->frame_count ||
        src < 1 || src > (int64_t)img->frame_count)
    {
        reply(term, k, false, "ENOENT:frame does not exist", img->client_id, number, 0);
        return;
    }

    const int sx = num_key(k, 'X', 0), sy = num_key(k, 'Y', 0);
    const int dx = num_key(k, 'x', 0), dy = num_key(k, 'y', 0);
    int w = num_key(k, 'w', 0), h = num_key(k, 'h', 0);
    if (w <= 0) w = img->width;
    if (h <= 0) h = img->height;

    if (sx < 0 || sy < 0 || dx < 0 || dy < 0 ||
        sx + w > img->width || sy + h > img->height ||
        dx + w > img->width || dy + h > img->height)
    {
        reply(term, k, false, "EINVAL:rectangle is outside the image", img->client_id, number, 0);
        return;
    }

    pixman_image_t *s = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, w, h,
        img->frames[src - 1].data + (size_t)sy * img->width + sx,
        img->width * 4);

    pixman_image_t *d = pixman_image_create_bits_no_clear(
        PIXMAN_a8r8g8b8, img->width, img->height,
        img->frames[dst - 1].data, img->width * 4);

    pixman_image_composite32(
        num_key(k, 'C', 0) == 1 ? PIXMAN_OP_SRC : PIXMAN_OP_OVER,
        s, NULL, d, 0, 0, 0, 0, dx, dy, w, h);

    pixman_image_unref(s);
    pixman_image_unref(d);

    img->revision++;
    kitty_placement_mark_image_dirty(term, img->id);
    render_refresh(term);

    reply(term, k, true, "OK", img->client_id, number, 0);
}

static bool
placement_covers_cell(const struct terminal *term, const struct grid *grid,
                      const struct kitty_placement *p, int row, int col)
{
    const int sb_top = grid_row_abs_to_sb(grid, term->rows, p->row);
    const int sb_row = grid->num_rows - term->rows + row;

    return sb_row >= sb_top && sb_row < sb_top + p->occ_rows &&
        col >= p->col && col < p->col + p->occ_cols;
}

static bool
placement_on_screen(const struct terminal *term, const struct grid *grid,
                    const struct kitty_placement *p)
{
    const int sb_top = grid_row_abs_to_sb(grid, term->rows, p->row);
    return sb_top + p->occ_rows - 1 >= grid->num_rows - term->rows;
}

static void
delete_cmd(struct terminal *term, const struct keys *k)
{
    const char what = chr_key(k, 'd', 'a');
    const char lower = tolower((unsigned char)what);
    const bool upper = isupper((unsigned char)what);

    const uint32_t client_id = num_key(k, 'i', 0);
    const uint32_t number = num_key(k, 'I', 0);
    const uint32_t placement_id = num_key(k, 'p', 0);
    const int64_t x = num_key(k, 'x', 0);
    const int64_t y = num_key(k, 'y', 0);
    const int64_t z = num_key(k, 'z', 0);

    struct kitty_image *by_id = find_by_client_id(term, client_id);
    struct kitty_image *by_number = find_newest_by_number(term, number);

    const bool location_based = lower == 'a' || lower == 'c' || lower == 'p' ||
        lower == 'q' || lower == 'x' || lower == 'y';

    uint32_t *affected = NULL;
    size_t affected_count = 0;
    size_t affected_cap = 0;

    struct grid *grids[2] = {&term->normal, &term->alt};

    for (size_t g = 0; g < 2; g++) {
        struct grid *grid = grids[g];

        if (location_based && grid != term->grid)
            continue;

        tll_foreach(grid->kitty_placements, it) {
            struct kitty_placement *p = &it->item;
            bool match = false;

            switch (lower) {
            case 'a':
                match = placement_on_screen(term, grid, p);
                break;

            case 'i':
                match = by_id != NULL && p->image_id == by_id->id &&
                    (placement_id == 0 || p->placement_id == placement_id);
                break;

            case 'n':
                match = by_number != NULL && p->image_id == by_number->id &&
                    (placement_id == 0 || p->placement_id == placement_id);
                break;

            case 'c':
                match = placement_covers_cell(
                    term, grid, p, grid->cursor.point.row, grid->cursor.point.col);
                break;

            case 'p':
            case 'q':
                match = x >= 1 && x <= term->cols && y >= 1 && y <= term->rows &&
                    placement_covers_cell(term, grid, p, y - 1, x - 1);
                if (lower == 'q')
                    match = match && p->z == z;
                break;

            case 'x':
                match = x >= 1 && x <= term->cols && placement_on_screen(term, grid, p) &&
                    x - 1 >= p->col && x - 1 < p->col + p->occ_cols;
                break;

            case 'y':
                match = y >= 1 && y <= term->rows && placement_covers_cell(
                    term, grid, p, y - 1, p->col);
                break;

            case 'z':
                match = p->z == z;
                break;

            case 'r': {
                const struct kitty_image *img = NULL;
                tll_foreach(term->kitty_graphics.images, img_it) {
                    if (img_it->item.id == p->image_id) {
                        img = &img_it->item;
                        break;
                    }
                }
                match = img != NULL && img->client_id >= x && img->client_id <= y;
                break;
            }

            default:
                break;
            }

            if (!match)
                continue;

            if (affected_count == affected_cap) {
                affected_cap = affected_cap ? affected_cap * 2 : 16;
                affected = xrealloc(affected, affected_cap * sizeof(affected[0]));
            }
            affected[affected_count++] = p->image_id;

            kitty_placement_remove(term, grid, p);
        }
    }

    if (upper) {
        switch (lower) {
        case 'i':
            if (by_id != NULL)
                image_remove(term, by_id->id);
            break;

        case 'n':
            if (by_number != NULL)
                image_remove(term, by_number->id);
            break;

        case 'r':
            tll_foreach(term->kitty_graphics.images, it) {
                if (it->item.client_id >= x && it->item.client_id <= y &&
                    !image_has_placements(term, it->item.id))
                {
                    image_remove(term, it->item.id);
                    break;
                }
            }
            break;

        default:
            break;
        }

        for (size_t i = 0; i < affected_count; i++) {
            if (!image_has_placements(term, affected[i]))
                image_remove(term, affected[i]);
        }
    }

    free(affected);
    render_refresh(term);
}

static void
execute(struct terminal *term, const struct keys *k, const char *payload,
        size_t payload_len)
{
    const char action = chr_key(k, 'a', 't');
    const uint32_t client_id = num_key(k, 'i', 0);
    const uint32_t number = num_key(k, 'I', 0);
    const uint32_t placement_id = num_key(k, 'p', 0);

    if (client_id != 0 && number != 0) {
        reply(term, k, false, "EINVAL:both i and I are given", client_id, number, placement_id);
        return;
    }

    switch (action) {
    case 't':
        transmit_cmd(term, k, client_id, number, placement_id, payload, payload_len, false);
        break;

    case 'T':
        transmit_cmd(term, k, client_id, number, placement_id, payload, payload_len, true);
        break;

    case 'q':
        query_cmd(term, k, payload, payload_len);
        break;

    case 'p':
        place_cmd(term, k);
        break;

    case 'd':
        delete_cmd(term, k);
        break;

    case 'f':
        frame_cmd(term, k, payload, payload_len);
        break;

    case 'a':
        animation_cmd(term, k);
        break;

    case 'c':
        compose_cmd(term, k);
        break;

    default:
        reply(term, k, false, "EINVAL:unknown action", client_id, number, placement_id);
        break;
    }
}

static bool
pending_append(struct pending *p, const char *data, size_t len)
{
    if (p->length + len > KITTY_MAX_PAYLOAD)
        return false;

    if (p->length + len + 1 > p->capacity) {
        size_t cap = p->capacity ? p->capacity : 4096;
        while (p->length + len + 1 > cap)
            cap *= 2;

        char *grown = realloc(p->payload, cap);
        if (grown == NULL)
            return false;

        p->payload = grown;
        p->capacity = cap;
    }

    memcpy(&p->payload[p->length], data, len);
    p->length += len;
    p->payload[p->length] = '\0';
    return true;
}

static void
pending_free(struct terminal *term)
{
    struct pending *p = term->kitty_graphics.pending;
    if (p == NULL)
        return;

    free(p->payload);
    free(p);
    term->kitty_graphics.pending = NULL;
}

void
kitty_graphics(struct terminal *term, const char *data, size_t len)
{
    if (len == 0 || data[0] != 'G')
        return;

    const char *ctrl = data + 1;
    size_t ctrl_len = len - 1;
    const char *payload = "";
    size_t payload_len = 0;

    for (size_t i = 1; i < len; i++) {
        if (data[i] == ';') {
            ctrl_len = i - 1;
            payload = &data[i + 1];
            payload_len = len - i - 1;
            break;
        }
    }

    struct keys keys = {0};
    parse_keys(ctrl, ctrl_len, &keys);

    struct pending *p = term->kitty_graphics.pending;
    const char medium = chr_key(&keys, 't', 'd');
    const bool more = num_key(&keys, 'm', 0) == 1 && medium == 'd';

    if (p != NULL && !has_key(&keys, 'a') && medium == 'd') {
        if (has_key(&keys, 'q')) {
            p->keys.set['q'] = true;
            p->keys.value['q'] = num_key(&keys, 'q', 0);
        }

        if (!pending_append(p, payload, payload_len)) {
            reply(term, &p->keys, false, "EFBIG:Image data is too large",
                  num_key(&p->keys, 'i', 0), num_key(&p->keys, 'I', 0), 0);
            pending_free(term);
            return;
        }

        if (more)
            return;

        struct keys final_keys = p->keys;
        char *all = p->payload;
        const size_t all_len = p->length;
        term->kitty_graphics.pending = NULL;
        free(p);

        execute(term, &final_keys, all ? all : "", all_len);
        free(all);
        return;
    }

    if (p != NULL)
        pending_free(term);

    if (more) {
        p = xcalloc(1, sizeof(*p));
        p->keys = keys;
        if (!pending_append(p, payload, payload_len)) {
            free(p->payload);
            free(p);
            reply(term, &keys, false, "EFBIG:Image data is too large",
                  num_key(&keys, 'i', 0), num_key(&keys, 'I', 0), 0);
            return;
        }
        term->kitty_graphics.pending = p;
        return;
    }

    execute(term, &keys, payload, payload_len);
}

void
kitty_graphics_sweep(struct terminal *term)
{
    bool removed;
    do {
        removed = false;
        tll_foreach(term->kitty_graphics.images, it) {
            if (it->item.client_id != 0 || it->item.number != 0 ||
                image_has_placements(term, it->item.id))
            {
                continue;
            }

            image_remove(term, it->item.id);
            removed = true;
            break;
        }
    } while (removed);

#if defined(__GLIBC__)
    if (removed)
        malloc_trim(0);
#endif
}

void
kitty_graphics_fini(struct terminal *term)
{
    pending_free(term);

    tll_foreach(term->kitty_graphics.images, it) {
        image_free_frames(&it->item);
        tll_remove(term->kitty_graphics.images, it);
    }

    term->kitty_graphics.bytes = 0;

    if (term->kitty_graphics.anim_timer_fd >= 0) {
        fdm_del(term->fdm, term->kitty_graphics.anim_timer_fd);
        term->kitty_graphics.anim_timer_fd = -1;
    }

    tll_free(term->kitty_graphics.images);
}

void
kitty_graphics_reset(struct terminal *term)
{
    pending_free(term);
    kitty_placement_erase_all(term, &term->normal);
    kitty_placement_erase_all(term, &term->alt);

    tll_foreach(term->kitty_graphics.images, it) {
        image_free_frames(&it->item);
        tll_remove(term->kitty_graphics.images, it);
    }

    term->kitty_graphics.bytes = 0;
    disarm_timer(term);
}

void
kitty_graphics_clear_screen(struct terminal *term)
{
    kitty_placement_erase_screen(term, term->grid);
    render_refresh(term);
}

void
kitty_graphics_clear_scrollback(struct terminal *term)
{
    kitty_placement_erase_scrollback(term, term->grid);
    render_refresh(term);
}

void
kitty_graphics_clear_grid(struct terminal *term, struct grid *grid)
{
    kitty_placement_erase_all(term, grid);
}
