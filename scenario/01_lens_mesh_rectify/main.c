#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <unistd.h>

/* UIO / u-dma-buf Device Names (discovered dynamically via sysfs) */
#define UIO_GPIO_NAME  "gpio0"
#define UIO_DMA_NAME   "axi_dma0"
#define UIO_CTRL_NAME  "align_ctrl0"

/* align_ctrl0 Register Offsets (matching config.gtr) */
#define CTRL_K1_Q16    0x00u
#define CTRL_K2_Q16    0x04u
#define CTRL_K3_Q16    0x08u
#define CTRL_KS_X_Q12  0x0Cu
#define CTRL_KS_Y_Q12  0x10u
#define CTRL_ROT_DEG   0x14u
#define CTRL_FLAGS     0x18u
#define CTRL_FRAME_SEQ 0x1Cu
#define CTRL_OFFSET_R  0x20u
#define CTRL_OFFSET_G  0x24u
#define CTRL_OFFSET_B  0x28u
#define CTRL_SHARPNESS 0x2Cu
#define CTRL_MOSAIC    0x30u
#define CTRL_GUIDE_XY  0x34u
#define CTRL_SRC_SEQ   0x38u /* SHM RW counter incremented whenever src_mem content changes */
#define CTRL_SRC_FRAME 0x3Cu /* SHM RW command: selected frame index inside builtin_drive.rle */
#define DEFAULT_GUIDE_XY ((128u << 16) | 128u)
#define CTRL_MESH_BASE 0x100u
#define MESH_N         9
#define MESH_COUNT     (MESH_N * MESH_N) /* 81 points (8x8 cells of 32x32 px) */

#define FLAG_BILINEAR  (1u << 0)
#define FLAG_XOR_GUIDE (1u << 1)
#define FLAG_BYPASS    (1u << 2)
#define FLAG_MESH_EN   (1u << 3)
#define FLAG_EXT_SRC   (1u << 4) /* Preserve external image uploaded to src_mem */

/* PG021 AXI DMA Simple-Mode Register Offsets */
#define MM2S_DMACR    0x00u
#define MM2S_DMASR    0x04u
#define MM2S_SA       0x18u
#define MM2S_LENGTH   0x28u
#define S2MM_DMACR    0x30u
#define S2MM_DMASR    0x34u
#define S2MM_DA       0x48u
#define S2MM_LENGTH   0x58u

#define DMACR_RS        (1u << 0)
#define DMACR_RESET     (1u << 2)
#define DMACR_IOC_IRQEN (1u << 12)
#define DMASR_IDLE      (1u << 1)
#define DMASR_INT_ERR   (1u << 4)
#define DMASR_DEC_ERR   (1u << 6)
#define DMASR_IOC_IRQ   (1u << 12)
#define DMASR_ERR_MASK  (DMASR_INT_ERR | DMASR_DEC_ERR)
#define DMASR_IRQ_MASK  0x7000u

/* Linux u-dma-buf DMA directions */
#define DMA_BIDIRECTIONAL 0u
#define DMA_TO_DEVICE     1u
#define DMA_FROM_DEVICE   2u
#define UDMABUF_SRC_DEV   "udmabuf0"
#define UDMABUF_DST_DEV   "udmabuf1"
#define EVDEV_MAX_PROBE   16

static uint32_t g_src_phys = 0u;
static uint32_t g_dst_phys = 0u;
static size_t   g_src_size = 0u;
static size_t   g_dst_size = 0u;

#define IMG_W      256
#define IMG_H      256
#define IMG_PIXELS (IMG_W * IMG_H)
#define IMG_BYTES  (IMG_PIXELS * 4u)
#define OOB_PIXEL  0x000A101Au

#define HDMI_BMP_PATH "/tmp/hdmi_output.bmp"
#define HDMI_BMP_TMP  "/tmp/hdmi_output.bmp.tmp"

typedef struct {
    int32_t  k1_q16;
    int32_t  k2_q16;
    int32_t  k3_q16;
    int32_t  ks_x_q12;
    int32_t  ks_y_q12;
    int32_t  rot_deg;
    uint32_t flags;
    int32_t  off_r;
    int32_t  off_g;
    int32_t  off_b;
    int32_t  sharpness;
    uint32_t mosaic;
    uint32_t guide_xy;         /* {guide_y[7:0] << 16 | guide_x[7:0]} */
    uint32_t mesh[MESH_COUNT]; /* {dy_q10[15:0], dx_q10[15:0]} */
} AlignParams;

static inline uint32_t pack_mesh_pt(int16_t dx_q10, int16_t dy_q10) {
    return ((uint32_t)(uint16_t)dy_q10 << 16) | (uint32_t)(uint16_t)dx_q10;
}

static volatile bool g_running = true;

static void handle_sig(int sig) {
    (void)sig;
    g_running = false;
}

static inline uint32_t mmio_read(volatile uint32_t *base, uint32_t offset) {
    __sync_synchronize();
    return base[offset / 4u];
}

static inline void mmio_write(volatile uint32_t *base, uint32_t offset, uint32_t value) {
    base[offset / 4u] = value;
    __sync_synchronize();
}

/* Quarter-wave Q1.10 sine table matching vfpga_top.v bit-for-bit */
static const int32_t k_sin_q1[91] = {
    0, 18, 36, 54, 71, 89, 107, 125, 143, 160, 178, 195, 213, 230, 248, 265,
    282, 299, 316, 333, 350, 367, 384, 400, 416, 433, 449, 465, 481, 496, 512, 527,
    543, 558, 573, 587, 602, 616, 630, 644, 658, 672, 685, 698, 711, 724, 737, 749,
    761, 773, 784, 796, 807, 818, 828, 839, 849, 859, 868, 878, 887, 896, 904, 912,
    920, 928, 935, 943, 949, 956, 962, 968, 974, 979, 984, 989, 994, 998, 1002, 1005,
    1008, 1011, 1014, 1016, 1018, 1020, 1022, 1023, 1023, 1024, 1024
};

static int32_t sin_q10(int32_t deg) {
    while (deg < 0) deg += 360;
    while (deg >= 360) deg -= 360;
    if (deg <= 90)  return k_sin_q1[deg];
    if (deg <= 180) return k_sin_q1[180 - deg];
    if (deg <= 270) return -k_sin_q1[deg - 180];
    return -k_sin_q1[360 - deg];
}

static int32_t cos_q10(int32_t deg) {
    return sin_q10(deg + 90);
}

static uint8_t bilerp_ch(uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, uint8_t fu, uint8_t fv) {
    uint32_t w_fu = fu;
    uint32_t w_nfu = 256u - w_fu;
    uint32_t w_fv = fv;
    uint32_t w_nfv = 256u - w_fv;
    uint32_t top_v = ((uint32_t)c00 * w_nfu) + ((uint32_t)c10 * w_fu);
    uint32_t bot_v = ((uint32_t)c01 * w_nfu) + ((uint32_t)c11 * w_fu);
    return (uint8_t)(((top_v * w_nfv) + (bot_v * w_fv)) >> 16);
}

static uint8_t sharp_ch(uint8_t c, uint8_t l, uint8_t r, uint8_t u, uint8_t d, int32_t gain) {
    int32_t avg4 = ((int32_t)l + (int32_t)r + (int32_t)u + (int32_t)d) >> 2;
    int32_t diff = (int32_t)c - avg4;
    int32_t out_v = (int32_t)c + ((gain * diff) >> 4);
    if (out_v < 0) return 0u;
    if (out_v > 255) return 255u;
    return (uint8_t)out_v;
}

static uint8_t add_signed_ch(uint8_t c, int32_t off_s) {
    int32_t out_v = (int32_t)c + off_s;
    if (out_v < 0) return 0u;
    if (out_v > 255) return 255u;
    return (uint8_t)out_v;
}

/* Exact fixed-point reference matching vfpga_top.v (256x256 + 9x9 Mesh + Bypass) */
static uint32_t expected_rectify_pixel(const volatile uint32_t *src, int x, int y, const AlignParams *p) {
    if (p->flags & FLAG_BYPASS) {
        return src[y * IMG_W + x];
    }

    int64_t nx0 = (int64_t)(x - 128) << 3;
    int64_t ny0 = (int64_t)(y - 128) << 3;

    /* Stage 1: Lens-Correction-First (Brown-Conrady k1*r^2 + k2*r^4 + k3*r^6) */
    int64_t r2_q10 = (nx0 * nx0 + ny0 * ny0) >> 10;
    int64_t r4_q10 = (r2_q10 * r2_q10) >> 10;
    int64_t r6_q10 = (r4_q10 * r2_q10) >> 10;
    int64_t d_poly = ((int64_t)p->k1_q16 * r2_q10 +
                      (int64_t)p->k2_q16 * r4_q10 +
                      (int64_t)p->k3_q16 * r6_q10) >> 16;
    int64_t dist_q = 1024 + d_poly;
    int64_t nx1 = (nx0 * dist_q) >> 10;
    int64_t ny1 = (ny0 * dist_q) >> 10;

    /* Stage 2: Projective Keystone */
    int64_t sx_q12 = 4096 + (((int64_t)p->ks_x_q12 * ny1) >> 10);
    int64_t sy_q12 = 4096 + (((int64_t)p->ks_y_q12 * nx1) >> 10);
    int64_t nx2 = (nx1 * sx_q12) >> 12;
    int64_t ny2 = (ny1 * sy_q12) >> 12;

    /* Stage 3: Rotation */
    int64_t c_q = cos_q10(p->rot_deg);
    int64_t s_q = sin_q10(p->rot_deg);
    int64_t nx3 = (nx2 * c_q + ny2 * s_q) >> 10;
    int64_t ny3 = (-nx2 * s_q + ny2 * c_q) >> 10;

    /* Stage 3.5: 9x9 Local Mesh Displacement (8x8 cells of 32x32 px) */
    int64_t nx4 = nx3;
    int64_t ny4 = ny3;
    if (p->flags & FLAG_MESH_EN) {
        int gx = (x >> 5) & 7;
        int gy = (y >> 5) & 7;
        int base = gy * MESH_N + gx;
        uint32_t mw00 = p->mesh[base];
        uint32_t mw10 = p->mesh[base + 1];
        uint32_t mw01 = p->mesh[base + MESH_N];
        uint32_t mw11 = p->mesh[base + MESH_N + 1];

        int64_t tx = x & 31;
        int64_t ty = y & 31;
        int64_t ntx = 32 - tx;
        int64_t nty = 32 - ty;

        int64_t dx00 = (int16_t)(mw00 & 0xFFFFu);
        int64_t dx10 = (int16_t)(mw10 & 0xFFFFu);
        int64_t dx01 = (int16_t)(mw01 & 0xFFFFu);
        int64_t dx11 = (int16_t)(mw11 & 0xFFFFu);
        int64_t dy00 = (int16_t)((mw00 >> 16) & 0xFFFFu);
        int64_t dy10 = (int16_t)((mw10 >> 16) & 0xFFFFu);
        int64_t dy01 = (int16_t)((mw01 >> 16) & 0xFFFFu);
        int64_t dy11 = (int16_t)((mw11 >> 16) & 0xFFFFu);

        int64_t dx_top = dx00 * ntx + dx10 * tx;
        int64_t dx_bot = dx01 * ntx + dx11 * tx;
        int64_t dy_top = dy00 * ntx + dy10 * tx;
        int64_t dy_bot = dy01 * ntx + dy11 * tx;

        nx4 = nx3 + ((dx_top * nty + dx_bot * ty) >> 10);
        ny4 = ny3 + ((dy_top * nty + dy_bot * ty) >> 10);
    }

    /* Back to Q8 pixel coordinates (1024 norm -> 128 px -> *32) */
    int64_t u_q8 = (nx4 + 1024) << 5;
    int64_t v_q8 = (ny4 + 1024) << 5;
    int64_t u0_s = u_q8 >> 8;
    int64_t v0_s = v_q8 >> 8;
    uint8_t fu = (uint8_t)(u_q8 & 0xFF);
    uint8_t fv = (uint8_t)(v_q8 & 0xFF);

    bool in_bounds = (u0_s >= 0 && u0_s < IMG_W && v0_s >= 0 && v0_s < IMG_H);
    uint32_t m_mask = (p->mosaic == 0u) ? 0xFFu :
                      (p->mosaic == 1u) ? 0xFEu :
                      (p->mosaic == 2u) ? 0xFCu :
                      (p->mosaic == 3u) ? 0xF8u : 0xF0u;
    int u0 = (int)((uint32_t)u0_s & m_mask);
    int v0 = (int)((uint32_t)v0_s & m_mask);
    int u1 = (u0 == 255) ? 255 : (u0 + 1);
    int v1 = (v0 == 255) ? 255 : (v0 + 1);
    int nu_l = (u0 == 0) ? 0 : (u0 - 1);
    int nv_u = (v0 == 0) ? 0 : (v0 - 1);

    uint32_t p00 = OOB_PIXEL, p10 = OOB_PIXEL, p01 = OOB_PIXEL, p11 = OOB_PIXEL;
    uint32_t px_l = OOB_PIXEL, px_u = OOB_PIXEL;
    if (in_bounds) {
        p00 = src[v0 * IMG_W + u0];
        p10 = src[v0 * IMG_W + u1];
        p01 = src[v1 * IMG_W + u0];
        p11 = src[v1 * IMG_W + u1];
        px_l = src[v0 * IMG_W + nu_l];
        px_u = src[nv_u * IMG_W + u0];
    }

    uint32_t interp_px = p00;
    if ((p->flags & FLAG_BILINEAR) && p->mosaic == 0u) {
        uint8_t rr = bilerp_ch((p00 >> 16) & 0xFFu, (p10 >> 16) & 0xFFu, (p01 >> 16) & 0xFFu, (p11 >> 16) & 0xFFu, fu, fv);
        uint8_t gg = bilerp_ch((p00 >> 8) & 0xFFu,  (p10 >> 8) & 0xFFu,  (p01 >> 8) & 0xFFu,  (p11 >> 8) & 0xFFu,  fu, fv);
        uint8_t bb = bilerp_ch(p00 & 0xFFu,         p10 & 0xFFu,         p01 & 0xFFu,         p11 & 0xFFu,         fu, fv);
        interp_px = (p00 & 0xFF000000u) | ((uint32_t)rr << 16) | ((uint32_t)gg << 8) | bb;
    }

    uint32_t sharp_px = interp_px;
    if (in_bounds && p->sharpness != 0) {
        uint8_t rr = sharp_ch((interp_px >> 16) & 0xFFu, (px_l >> 16) & 0xFFu, (p10 >> 16) & 0xFFu, (px_u >> 16) & 0xFFu, (p01 >> 16) & 0xFFu, p->sharpness);
        uint8_t gg = sharp_ch((interp_px >> 8) & 0xFFu,  (px_l >> 8) & 0xFFu,  (p10 >> 8) & 0xFFu,  (px_u >> 8) & 0xFFu,  (p01 >> 8) & 0xFFu,  p->sharpness);
        uint8_t bb = sharp_ch(interp_px & 0xFFu,         px_l & 0xFFu,         p10 & 0xFFu,         px_u & 0xFFu,         p01 & 0xFFu,         p->sharpness);
        sharp_px = (interp_px & 0xFF000000u) | ((uint32_t)rr << 16) | ((uint32_t)gg << 8) | bb;
    }

    uint32_t rgb_px = (sharp_px & 0xFF000000u) |
                      ((uint32_t)add_signed_ch((sharp_px >> 16) & 0xFFu, p->off_r) << 16) |
                      ((uint32_t)add_signed_ch((sharp_px >> 8) & 0xFFu,  p->off_g) << 8)  |
                      ((uint32_t)add_signed_ch(sharp_px & 0xFFu,         p->off_b));

    if (p->flags & FLAG_XOR_GUIDE) {
        int gx = (int)(p->guide_xy & 0xFFu);
        int gy = (int)((p->guide_xy >> 16) & 0xFFu);
        int adx = (x >= gx) ? (x - gx) : (gx - x);
        int ady = (y >= gy) ? (y - gy) : (gy - y);
        bool on_h_axis = (ady == 0);
        bool on_v_axis = (adx == 0);
        bool on_h_tick = (((adx & 31) == 0) && (ady <= 6)) || (((adx & 15) == 0) && (ady <= 3));
        bool on_v_tick = (((ady & 31) == 0) && (adx <= 6)) || (((ady & 15) == 0) && (adx <= 3));
        if (on_h_axis || on_v_axis || on_h_tick || on_v_tick) {
            rgb_px = (rgb_px & 0xFF000000u) | ((rgb_px & 0x00FFFFFFu) ^ 0x00FFFFFFu);
        }
    }
    return rgb_px;
}

static void read_align_params(volatile uint32_t *ctrl, AlignParams *p) {
    p->k1_q16    = (int32_t)mmio_read(ctrl, CTRL_K1_Q16);
    p->k2_q16    = (int32_t)mmio_read(ctrl, CTRL_K2_Q16);
    p->k3_q16    = (int32_t)mmio_read(ctrl, CTRL_K3_Q16);
    p->ks_x_q12  = (int32_t)mmio_read(ctrl, CTRL_KS_X_Q12);
    p->ks_y_q12  = (int32_t)mmio_read(ctrl, CTRL_KS_Y_Q12);
    p->rot_deg   = (int32_t)mmio_read(ctrl, CTRL_ROT_DEG);
    p->flags     = mmio_read(ctrl, CTRL_FLAGS);
    p->off_r     = (int32_t)mmio_read(ctrl, CTRL_OFFSET_R);
    p->off_g     = (int32_t)mmio_read(ctrl, CTRL_OFFSET_G);
    p->off_b     = (int32_t)mmio_read(ctrl, CTRL_OFFSET_B);
    p->sharpness = (int32_t)mmio_read(ctrl, CTRL_SHARPNESS);
    p->mosaic    = mmio_read(ctrl, CTRL_MOSAIC) & 0x7u;
    p->guide_xy  = mmio_read(ctrl, CTRL_GUIDE_XY);
    for (int i = 0; i < MESH_COUNT; i++) {
        p->mesh[i] = mmio_read(ctrl, CTRL_MESH_BASE + (uint32_t)i * 4u);
    }
}

static void write_align_params(volatile uint32_t *ctrl, const AlignParams *p) {
    mmio_write(ctrl, CTRL_K1_Q16,    (uint32_t)p->k1_q16);
    mmio_write(ctrl, CTRL_K2_Q16,    (uint32_t)p->k2_q16);
    mmio_write(ctrl, CTRL_K3_Q16,    (uint32_t)p->k3_q16);
    mmio_write(ctrl, CTRL_KS_X_Q12,  (uint32_t)p->ks_x_q12);
    mmio_write(ctrl, CTRL_KS_Y_Q12,  (uint32_t)p->ks_y_q12);
    mmio_write(ctrl, CTRL_ROT_DEG,   (uint32_t)p->rot_deg);
    mmio_write(ctrl, CTRL_FLAGS,     p->flags);
    mmio_write(ctrl, CTRL_OFFSET_R,  (uint32_t)p->off_r);
    mmio_write(ctrl, CTRL_OFFSET_G,  (uint32_t)p->off_g);
    mmio_write(ctrl, CTRL_OFFSET_B,  (uint32_t)p->off_b);
    mmio_write(ctrl, CTRL_SHARPNESS, (uint32_t)p->sharpness);
    mmio_write(ctrl, CTRL_MOSAIC,    p->mosaic > 4u ? 4u : p->mosaic);
    mmio_write(ctrl, CTRL_GUIDE_XY,  p->guide_xy);
    for (int i = 0; i < MESH_COUNT; i++) {
        mmio_write(ctrl, CTRL_MESH_BASE + (uint32_t)i * 4u, p->mesh[i]);
    }
    usleep(12000);
}

static bool params_equal(const AlignParams *a, const AlignParams *b) {
    if (a->k1_q16 != b->k1_q16 || a->k2_q16 != b->k2_q16 ||
        a->k3_q16 != b->k3_q16 || a->ks_x_q12 != b->ks_x_q12 ||
        a->ks_y_q12 != b->ks_y_q12 || a->rot_deg != b->rot_deg ||
        a->flags != b->flags || a->off_r != b->off_r ||
        a->off_g != b->off_g || a->off_b != b->off_b ||
        a->sharpness != b->sharpness || a->mosaic != b->mosaic ||
        a->guide_xy != b->guide_xy) {
        return false;
    }
    return memcmp(a->mesh, b->mesh, sizeof(a->mesh)) == 0;
}

/* Pre-distorted built-in camera clip (256x256, barrel distortion k1=-0.12 baked offline)
 * Frames 0..15 match assets/builtin_checker.bmp bit-for-bit; frames 16..63 are drive frames. */
#define BUILTIN_VIDEO_PATH     "assets/builtin_drive.rle"
#define DEFAULT_RECTIFY_K1_Q16 (-7864) /* -0.12 in Q1.16 matching built-in assets */

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

typedef struct {
    uint8_t  *data;
    size_t    size;
    uint32_t  frame_count;
} Gar1Clip;

static Gar1Clip g_builtin_clip = { NULL, 0u, 0u };

static bool load_gar1_clip(const char *path, Gar1Clip *clip) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "Failed to open built-in video asset: %s\n", path);
        return false;
    }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long fsz = ftell(fp);
    if (fsz < 16 || fsz > 16 * 1024 * 1024) {
        fprintf(stderr, "Invalid GAR1 asset size (%ld): %s\n", fsz, path);
        fclose(fp);
        return false;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return false; }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf) { fclose(fp); return false; }
    if (fread(buf, 1, (size_t)fsz, fp) != (size_t)fsz) {
        free(buf);
        fclose(fp);
        return false;
    }
    fclose(fp);

    if (memcmp(buf, "GAR1", 4) != 0) {
        fprintf(stderr, "Invalid GAR1 magic: %s\n", path);
        free(buf);
        return false;
    }
    uint16_t w   = read_le16(&buf[4]);
    uint16_t h   = read_le16(&buf[6]);
    uint32_t cnt = read_le32(&buf[8]);
    if (w != IMG_W || h != IMG_H || cnt == 0u || (size_t)fsz < 16u + (size_t)cnt * 8u) {
        fprintf(stderr, "Invalid GAR1 header (%ux%u, frames=%u): %s\n", w, h, cnt, path);
        free(buf);
        return false;
    }
    clip->data = buf;
    clip->size = (size_t)fsz;
    clip->frame_count = cnt;
    return true;
}

static bool decode_gar1_frame(const Gar1Clip *clip, uint32_t frame_idx, volatile uint32_t *src_buf) {
    if (!clip || !clip->data || clip->frame_count == 0u) return false;
    uint32_t idx = frame_idx % clip->frame_count;
    size_t entry = 16u + (size_t)idx * 8u;
    uint32_t off = read_le32(&clip->data[entry]);
    uint32_t len = read_le32(&clip->data[entry + 4u]);
    if ((size_t)off > clip->size || (size_t)len > clip->size - (size_t)off) return false;

    const uint8_t *p   = clip->data + off;
    const uint8_t *end = p + len;
    uint32_t pi = 0u;
    while (p < end && pi < IMG_PIXELS) {
        uint8_t tok = *p++;
        if (tok < 0x80u) {
            uint32_t run = (uint32_t)tok + 1u;
            if ((size_t)(end - p) < 3u || pi + run > IMG_PIXELS) return false;
            uint32_t px = ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[0];
            p += 3;
            for (uint32_t k = 0; k < run; k++) src_buf[pi++] = px;
        } else {
            uint32_t lit = (uint32_t)(tok - 0x7Fu);
            if ((size_t)(end - p) < (size_t)lit * 3u || pi + lit > IMG_PIXELS) return false;
            for (uint32_t k = 0; k < lit; k++) {
                src_buf[pi++] = ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[0];
                p += 3;
            }
        }
    }
    return (pi == IMG_PIXELS);
}

static void free_gar1_clip(Gar1Clip *clip) {
    if (clip && clip->data) {
        free(clip->data);
        clip->data = NULL;
        clip->size = 0u;
        clip->frame_count = 0u;
    }
}

static void write_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* After-only 256x256 24-bit BMP (~192 KiB) for HDMI Output pane */
static int write_hdmi_bmp(const volatile uint32_t *dst_buf) {
    const uint32_t row_bytes = (uint32_t)(IMG_W * 3); /* 768 bytes, 4-byte aligned */
    const uint32_t pix_bytes = row_bytes * (uint32_t)IMG_H;

    FILE *fp = fopen(HDMI_BMP_TMP, "wb");
    if (!fp) return -1;

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    write_le32(&hdr[2], 54u + pix_bytes);
    write_le32(&hdr[10], 54u);
    write_le32(&hdr[14], 40u);
    write_le32(&hdr[18], (uint32_t)IMG_W);
    write_le32(&hdr[22], (uint32_t)IMG_H);
    write_le16(&hdr[26], 1u);
    write_le16(&hdr[28], 24u);
    write_le32(&hdr[34], pix_bytes);
    if (fwrite(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        return -1;
    }

    uint8_t row[IMG_W * 3];
    for (int y = IMG_H - 1; y >= 0; y--) {
        for (int x = 0; x < IMG_W; x++) {
            uint32_t px = dst_buf[y * IMG_W + x];
            row[x * 3 + 0] = (uint8_t)(px & 0xFFu);         /* B */
            row[x * 3 + 1] = (uint8_t)((px >> 8) & 0xFFu);  /* G */
            row[x * 3 + 2] = (uint8_t)((px >> 16) & 0xFFu); /* R */
        }
        if (fwrite(row, 1, row_bytes, fp) != row_bytes) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return rename(HDMI_BMP_TMP, HDMI_BMP_PATH);
}

static int read_sysfs_u64(const char *path, uint64_t *out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    char buf[64];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    char *endp = NULL;
    unsigned long long v = strtoull(buf, &endp, 0);
    if (endp == buf) return -1;
    *out = (uint64_t)v;
    return 0;
}

static int write_sysfs_u64(const char *path, uint64_t val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)val);
    ssize_t n = write(fd, buf, (size_t)len);
    close(fd);
    return (n == len) ? 0 : -1;
}

static int udmabuf_sync(const char *dev, uint64_t offset, uint64_t size, uint64_t direction, bool for_cpu) {
    char p[256];
    snprintf(p, sizeof(p), "/sys/class/u-dma-buf/%s/sync_offset", dev);
    if (write_sysfs_u64(p, offset) != 0) return -1;
    snprintf(p, sizeof(p), "/sys/class/u-dma-buf/%s/sync_size", dev);
    if (write_sysfs_u64(p, size) != 0) return -1;
    snprintf(p, sizeof(p), "/sys/class/u-dma-buf/%s/sync_direction", dev);
    if (write_sysfs_u64(p, direction) != 0) return -1;
    snprintf(p, sizeof(p), "/sys/class/u-dma-buf/%s/%s", dev, for_cpu ? "sync_for_cpu" : "sync_for_device");
    return write_sysfs_u64(p, 1);
}

static int read_sysfs_str(const char *path, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, out, out_sz - 1);
    close(fd);
    if (n <= 0) return -1;
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return 0;
}

static volatile uint32_t *open_and_map_uio(const char *target_name, size_t *out_size, int *out_fd) {
    DIR *dir = opendir("/sys/class/uio");
    if (!dir) return NULL;
    struct dirent *ent;
    char p[320], name[128], dev_path[320];
    volatile uint32_t *mapped = NULL;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "uio", 3) != 0) continue;
        snprintf(p, sizeof(p), "/sys/class/uio/%s/name", ent->d_name);
        if (read_sysfs_str(p, name, sizeof(name)) != 0) continue;
        if (strcmp(name, target_name) != 0) continue;

        uint64_t map_sz = 0;
        snprintf(p, sizeof(p), "/sys/class/uio/%s/maps/map0/size", ent->d_name);
        if (read_sysfs_u64(p, &map_sz) != 0 || map_sz == 0) break;

        snprintf(dev_path, sizeof(dev_path), "/dev/%s", ent->d_name);
        int fd = open(dev_path, O_RDWR);
        if (fd < 0) break;
        void *ptr = mmap(NULL, (size_t)map_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr == MAP_FAILED) {
            close(fd);
            break;
        }
        if (out_size) *out_size = (size_t)map_sz;
        if (out_fd) *out_fd = fd;
        else close(fd);
        mapped = (volatile uint32_t *)ptr;
        break;
    }
    closedir(dir);
    return mapped;
}

static volatile uint32_t *map_udmabuf_region(const char *dev_name, uint32_t expected_size, uint32_t *out_phys, size_t *out_size) {
    char p[256];
    uint64_t phys = 0, sz = 0;
    snprintf(p, sizeof(p), "/sys/class/u-dma-buf/%s/phys_addr", dev_name);
    if (read_sysfs_u64(p, &phys) != 0) return NULL;
    snprintf(p, sizeof(p), "/sys/class/u-dma-buf/%s/size", dev_name);
    if (read_sysfs_u64(p, &sz) != 0 || sz < expected_size) return NULL;

    snprintf(p, sizeof(p), "/dev/%s", dev_name);
    int fd = open(p, O_RDWR);
    if (fd < 0) return NULL;
    void *ptr = mmap(NULL, (size_t)sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) return NULL;
    if (out_phys) *out_phys = (uint32_t)phys;
    if (out_size) *out_size = (size_t)sz;
    return (volatile uint32_t *)ptr;
}

static int axi_dma_soft_reset(volatile uint32_t *dma) {
    mmio_write(dma, MM2S_DMACR, DMACR_RESET);
    for (int i = 0; i < 200; i++) {
        uint32_t mm2s_sr = mmio_read(dma, MM2S_DMASR);
        uint32_t s2mm_sr = mmio_read(dma, S2MM_DMASR);
        if (((mmio_read(dma, MM2S_DMACR) | mmio_read(dma, S2MM_DMACR)) & DMACR_RESET) == 0 &&
            (mm2s_sr & DMASR_IDLE) && (s2mm_sr & DMASR_IDLE) &&
            ((mm2s_sr | s2mm_sr) & (DMASR_IRQ_MASK | DMASR_ERR_MASK)) == 0) {
            return 0;
        }
        usleep(1000);
    }
    return -1;
}

static int poll_channel_done(volatile uint32_t *dma, uint32_t sr_offset, uint32_t mask, uint32_t *out_sr) {
    for (int i = 0; i < 5000; i++) {
        uint32_t sr = mmio_read(dma, sr_offset);
        if (sr & mask) {
            if (out_sr) *out_sr = sr;
            return 0;
        }
        usleep(1000);
    }
    if (out_sr) *out_sr = mmio_read(dma, sr_offset);
    return -1;
}

typedef enum {
    SRC_KIND_NONE    = 0,
    SRC_KIND_BUILTIN = 1,
    SRC_KIND_VIDEO   = 2,
    SRC_KIND_EXT     = 3
} SrcKind;

static SrcKind  g_src_kind = SRC_KIND_NONE;
static uint32_t g_last_src_frame = 0u;

static uint32_t clamp_clip_frame(const Gar1Clip *clip, uint32_t req) {
    if (!clip || clip->frame_count == 0u) return 0u;
    return (req >= clip->frame_count) ? (clip->frame_count - 1u) : req;
}

static uint32_t bump_src_seq(volatile uint32_t *ctrl) {
    uint32_t next = mmio_read(ctrl, CTRL_SRC_SEQ) + 1u;
    mmio_write(ctrl, CTRL_SRC_SEQ, next);
    return next;
}

static bool run_rectify_frame_ex(volatile uint32_t *dma, volatile uint32_t *ctrl,
                                 volatile uint32_t *src, volatile uint32_t *dst,
                                 bool is_video, uint32_t video_tick,
                                 bool verify_pixels, uint32_t *out_mismatches) {
    AlignParams p;
    read_align_params(ctrl, &p);

    if (axi_dma_soft_reset(dma) != 0) return false;
    if (p.flags & FLAG_EXT_SRC) {
        /* External image mode: preserve src_mem uploaded via /api/shm/write */
        g_src_kind = SRC_KIND_EXT;
    } else if (is_video) {
        if (!decode_gar1_frame(&g_builtin_clip, video_tick, src)) return false;
        g_src_kind = SRC_KIND_VIDEO;
        (void)bump_src_seq(ctrl);
    } else {
        uint32_t req_frame = clamp_clip_frame(&g_builtin_clip, mmio_read(ctrl, CTRL_SRC_FRAME));
        if (g_src_kind != SRC_KIND_BUILTIN || req_frame != g_last_src_frame) {
            if (!decode_gar1_frame(&g_builtin_clip, req_frame, src)) return false;
            g_src_kind = SRC_KIND_BUILTIN;
            g_last_src_frame = req_frame;
            (void)bump_src_seq(ctrl);
        }
    }
    /* Avoid CPU memset(dst, 0, ...) before S2MM: dirty cache lines can overwrite DMA output on write-back ARM caches */
    __sync_synchronize();
    if (udmabuf_sync(UDMABUF_SRC_DEV, 0, IMG_BYTES, DMA_TO_DEVICE, false) != 0) return false;

    mmio_write(dma, S2MM_DMACR, DMACR_RS | DMACR_IOC_IRQEN);
    mmio_write(dma, S2MM_DA, g_dst_phys);
    mmio_write(dma, S2MM_LENGTH, IMG_BYTES);

    mmio_write(dma, MM2S_DMACR, DMACR_RS | DMACR_IOC_IRQEN);
    mmio_write(dma, MM2S_SA, g_src_phys);
    mmio_write(dma, MM2S_LENGTH, IMG_BYTES);

    uint32_t mm2s_sr = 0, s2mm_sr = 0;
    if (poll_channel_done(dma, MM2S_DMASR, DMASR_IOC_IRQ | DMASR_ERR_MASK, &mm2s_sr) != 0 ||
        poll_channel_done(dma, S2MM_DMASR, DMASR_IOC_IRQ | DMASR_ERR_MASK, &s2mm_sr) != 0) {
        return false;
    }
    mmio_write(dma, MM2S_DMASR, DMASR_IOC_IRQ);
    mmio_write(dma, S2MM_DMASR, DMASR_IOC_IRQ);
    if ((mm2s_sr | s2mm_sr) & DMASR_ERR_MASK) return false;

    if (udmabuf_sync(UDMABUF_DST_DEV, 0, IMG_BYTES, DMA_FROM_DEVICE, true) != 0) return false;
    __sync_synchronize();

    if (verify_pixels) {
        uint32_t mismatches = 0;
        for (int y = 0; y < IMG_H; y++) {
            for (int x = 0; x < IMG_W; x++) {
                uint32_t exp = expected_rectify_pixel(src, x, y, &p);
                uint32_t got = dst[y * IMG_W + x];
                if (got != exp) {
                    if (mismatches < 3) printf("    [mismatch] (%d,%d) exp=0x%08X got=0x%08X\n", x, y, exp, got);
                    mismatches++;
                }
            }
        }
        if (out_mismatches) *out_mismatches = mismatches;
        if (mismatches != 0) return false;
    }

    mmio_write(ctrl, CTRL_FRAME_SEQ, mmio_read(ctrl, CTRL_FRAME_SEQ) + 1u);
    return (write_hdmi_bmp(dst) == 0);
}

static bool run_rectify_frame(volatile uint32_t *dma, volatile uint32_t *ctrl,
                              volatile uint32_t *src, volatile uint32_t *dst,
                              uint32_t *out_mismatches) {
    return run_rectify_frame_ex(dma, ctrl, src, dst, false, 0u, true, out_mismatches);
}

static bool test_case(const char *label, volatile uint32_t *dma, volatile uint32_t *ctrl,
                      volatile uint32_t *src, volatile uint32_t *dst, const AlignParams *p) {
    printf("\n%s\n", label);
    write_align_params(ctrl, p);
    uint32_t mismatches = 0;
    if (!run_rectify_frame(dma, ctrl, src, dst, &mismatches)) {
        printf("  [FAIL] mismatches=%u\n", mismatches);
        return false;
    }
    printf("  [PASS] %u pixels matched RTL bit-for-bit -> %s updated\n", (unsigned)IMG_PIXELS, HDMI_BMP_PATH);
    return true;
}

static bool test_irq_and_errors(volatile uint32_t *dma, volatile uint32_t *dst, int uio_fd) {
    printf("\n[Test 4] Completion IRQ (/dev/uio0), W1C & Error Flags...\n");
    if (axi_dma_soft_reset(dma) != 0) return false;

    if (uio_fd >= 0) {
        uint32_t unmask = 1u;
        (void)write(uio_fd, &unmask, sizeof(unmask));
    }
    if (udmabuf_sync(UDMABUF_SRC_DEV, 0, IMG_BYTES, DMA_TO_DEVICE, false) != 0) return false;
    mmio_write(dma, S2MM_DMACR, DMACR_RS | DMACR_IOC_IRQEN);
    mmio_write(dma, S2MM_DA, g_dst_phys);
    mmio_write(dma, S2MM_LENGTH, IMG_BYTES);
    mmio_write(dma, MM2S_DMACR, DMACR_RS | DMACR_IOC_IRQEN);
    mmio_write(dma, MM2S_SA, g_src_phys);
    mmio_write(dma, MM2S_LENGTH, IMG_BYTES);

    uint32_t irq_cnt = 0;
    if (uio_fd >= 0) {
        struct pollfd pfd = { .fd = uio_fd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, 5000) <= 0 || read(uio_fd, &irq_cnt, sizeof(irq_cnt)) != (ssize_t)sizeof(irq_cnt)) {
            printf("  [FAIL] UIO IRQ timeout\n");
            return false;
        }
    }
    uint32_t sr = 0;
    if (poll_channel_done(dma, S2MM_DMASR, DMASR_IOC_IRQ, &sr) != 0) return false;
    mmio_write(dma, MM2S_DMASR, DMASR_IOC_IRQ);
    mmio_write(dma, S2MM_DMASR, DMASR_IOC_IRQ);
    (void)udmabuf_sync(UDMABUF_DST_DEV, 0, IMG_BYTES, DMA_FROM_DEVICE, true);
    usleep(5000);
    if ((mmio_read(dma, S2MM_DMASR) & DMASR_IRQ_MASK) != 0) {
        printf("  [FAIL] W1C clear failed\n");
        return false;
    }

    /* Decode error check */
    if (axi_dma_soft_reset(dma) != 0) return false;
    dst[0] = 0x00112233u;
    mmio_write(dma, MM2S_DMACR, DMACR_RS);
    mmio_write(dma, MM2S_SA, 0xDEADC000u);
    mmio_write(dma, MM2S_LENGTH, 256u);
    if (poll_channel_done(dma, MM2S_DMASR, DMASR_ERR_MASK, &sr) != 0 || !(sr & DMASR_DEC_ERR)) {
        printf("  [FAIL] Expected DMADecErr, got 0x%08X\n", sr);
        return false;
    }
    printf("  [PASS] IRQ (count=%u), W1C, and DMADecErr (0x%08X) verified\n", irq_cnt, sr);
    return true;
}

static int setup_uart_console(void) {
    int fd = open("/dev/ttyPS0", O_RDWR | O_NOCTTY);
    if (fd < 0) return -1;
    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        tio.c_oflag |= OPOST | ONLCR;
        tio.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG);
        tcsetattr(fd, TCSANOW, &tio);
    }
    tcflush(fd, TCIOFLUSH);
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    setvbuf(stdout, NULL, _IONBF, 0);
    return fd;
}

static bool evdev_test_bit(const unsigned char *bits, size_t len, unsigned int bit) {
    size_t byte_idx = bit / 8u;
    if (byte_idx >= len) return false;
    return (bits[byte_idx] & (1u << (bit % 8u))) != 0;
}

static int open_evdev_touch(char *out_path, size_t out_sz) {
    for (int i = 0; i < EVDEV_MAX_PROBE; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        unsigned char ev_bits[(EV_MAX / 8) + 1] = {0};
        unsigned char key_bits[(KEY_MAX / 8) + 1] = {0};
        unsigned char abs_bits[(ABS_MAX / 8) + 1] = {0};
        if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) >= 0 &&
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) >= 0 &&
            ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0 &&
            evdev_test_bit(ev_bits, sizeof(ev_bits), EV_KEY) &&
            evdev_test_bit(ev_bits, sizeof(ev_bits), EV_ABS) &&
            evdev_test_bit(key_bits, sizeof(key_bits), BTN_TOUCH) &&
            evdev_test_bit(abs_bits, sizeof(abs_bits), ABS_X) &&
            evdev_test_bit(abs_bits, sizeof(abs_bits), ABS_Y)) {
            if (out_path && out_sz > 0) {
                snprintf(out_path, out_sz, "%s", path);
            }
            return fd;
        }
        close(fd);
    }
    return -1;
}

static int scale_evdev_axis(int raw, int min_v, int max_v, int dst_size) {
    if (max_v <= min_v) return (raw < 0) ? 0 : (raw >= dst_size ? dst_size - 1 : raw);
    int64_t clamped = raw;
    if (clamped < min_v) clamped = min_v;
    if (clamped > max_v) clamped = max_v;
    return (int)((clamped - min_v) * (int64_t)(dst_size - 1) / (int64_t)(max_v - min_v));
}

int main(int argc, char **argv) {
    bool batch_mode = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--batch") == 0) batch_mode = true;
    }
    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    int uart_fd = batch_mode ? -1 : setup_uart_console();
    size_t gpio_size = 0, dma_size = 0, ctrl_size = 0;
    int gpio_fd = -1, dma_fd = -1, ctrl_fd = -1;

    volatile uint32_t *src  = map_udmabuf_region(UDMABUF_SRC_DEV, IMG_BYTES, &g_src_phys, &g_src_size);
    volatile uint32_t *dst  = map_udmabuf_region(UDMABUF_DST_DEV, IMG_BYTES, &g_dst_phys, &g_dst_size);
    volatile uint32_t *gpio = open_and_map_uio(UIO_GPIO_NAME, &gpio_size, &gpio_fd);
    volatile uint32_t *dma  = open_and_map_uio(UIO_DMA_NAME,  &dma_size,  &dma_fd);
    volatile uint32_t *ctrl = open_and_map_uio(UIO_CTRL_NAME, &ctrl_size, &ctrl_fd);
    if (!src || !gpio || !dma || !ctrl || !dst) {
        fprintf(stderr, "Failed to discover/mmap UIO or u-dma-buf regions\n");
        if (src)  munmap((void *)src, g_src_size);
        if (dst)  munmap((void *)dst, g_dst_size);
        if (gpio) munmap((void *)gpio, gpio_size);
        if (dma)  munmap((void *)dma, dma_size);
        if (ctrl) munmap((void *)ctrl, ctrl_size);
        if (gpio_fd >= 0) close(gpio_fd);
        if (dma_fd >= 0)  close(dma_fd);
        if (ctrl_fd >= 0) close(ctrl_fd);
        if (uart_fd >= 0) close(uart_fd);
        return 1;
    }

    int uio_fd = dma_fd;
    if (!load_gar1_clip(BUILTIN_VIDEO_PATH, &g_builtin_clip)) {
        munmap((void *)src, g_src_size);
        munmap((void *)dst, g_dst_size);
        munmap((void *)gpio, gpio_size);
        munmap((void *)dma, dma_size);
        munmap((void *)ctrl, ctrl_size);
        if (gpio_fd >= 0) close(gpio_fd);
        if (dma_fd >= 0)  close(dma_fd);
        if (ctrl_fd >= 0) close(ctrl_fd);
        if (uart_fd >= 0) close(uart_fd);
        return 1;
    }
    mmio_write(gpio, 0x04u, 0xFFFFFFFFu); /* All GPIO pins as inputs */

    AlignParams t1 = { 0 };
    t1.flags = FLAG_BILINEAR | FLAG_MESH_EN;
    t1.guide_xy = DEFAULT_GUIDE_XY;

    AlignParams t2 = { 0 };
    t2.k1_q16 = 16384; t2.k2_q16 = -4096; t2.k3_q16 = 1024;
    t2.flags = FLAG_BILINEAR | FLAG_MESH_EN;
    t2.guide_xy = DEFAULT_GUIDE_XY;

    AlignParams t3 = { 0 };
    t3.k1_q16 = 13107; t3.ks_x_q12 = 614; t3.ks_y_q12 = -410; t3.rot_deg = 18;
    t3.flags = FLAG_BILINEAR | FLAG_MESH_EN;
    t3.guide_xy = DEFAULT_GUIDE_XY;

    AlignParams t5 = { 0 };
    t5.k1_q16 = DEFAULT_RECTIFY_K1_Q16; /* Matches baked barrel distortion in built-in assets */
    t5.flags = FLAG_BILINEAR | FLAG_XOR_GUIDE | FLAG_MESH_EN;
    t5.guide_xy = DEFAULT_GUIDE_XY;

    AlignParams t6 = { 0 };
    t6.k1_q16 = 13107; t6.off_r = 32; t6.off_g = -16; t6.off_b = 12; t6.sharpness = 32; t6.mosaic = 1u;
    t6.flags = FLAG_BILINEAR | FLAG_XOR_GUIDE | FLAG_MESH_EN;
    t6.guide_xy = DEFAULT_GUIDE_XY;

    /* Test 7: 9x9 Local Mesh Warp (smooth radial + localized corner bulge) */
    AlignParams t7 = { 0 };
    t7.flags = FLAG_BILINEAR | FLAG_XOR_GUIDE | FLAG_MESH_EN;
    t7.guide_xy = DEFAULT_GUIDE_XY;
    for (int gy = 0; gy < MESH_N; gy++) {
        for (int gx = 0; gx < MESH_N; gx++) {
            int cx = gx - 4, cy = gy - 4;
            int16_t dx = (int16_t)(cx * 18);
            int16_t dy = (int16_t)(cy * 14);
            if (gx == 2 && gy == 2) { dx = 120; dy = -96; }
            if (gx == 6 && gy == 6) { dx = -112; dy = 88; }
            t7.mesh[gy * MESH_N + gx] = pack_mesh_pt(dx, dy);
        }
    }

    /* Test 8: Non-destructive All-Filters Bypass (keeps Test 7 mesh & filters, outputs raw source) */
    AlignParams t8 = t7;
    t8.k1_q16 = 16384;
    t8.rot_deg = 25;
    t8.off_r = 40;
    t8.sharpness = 24;
    t8.mosaic = 2u;
    t8.flags |= FLAG_BYPASS;

    /* Test 9: Off-center Ruler-Ticked XOR Guide (guide_x=96, guide_y=160) */
    AlignParams t9 = t5;
    t9.guide_xy = (160u << 16) | 96u;

    printf("============================================================\n");
    printf("  GridAligner-FBB: 01_lens_mesh_rectify (256x256 + 9x9 Mesh)\n");
    printf("  k1/k2/k3 -> KS -> Rot -> Mesh9x9 -> Mosaic -> Bilerp -> Sharp -> RGB\n");
    printf("============================================================\n");

    int exit_code = 0;
    if (batch_mode) {
        bool ok = true;
        ok &= test_case("[Test 1] Neutral Identity Pass-Through (256x256, Bilinear ON)...", dma, ctrl, src, dst, &t1);
        ok &= test_case("[Test 2] Brown-Conrady Lens Correction (k1/k2/k3 Q1.16)...", dma, ctrl, src, dst, &t2);
        ok &= test_case("[Test 3] Lens-First + Keystone X/Y + Rotation (Bilinear)...", dma, ctrl, src, dst, &t3);
        ok &= test_irq_and_errors(dma, dst, uio_fd);
        ok &= test_case("[Test 5] XOR Crosshair Guide Overlay (FLAGS[1]=1)...", dma, ctrl, src, dst, &t5);
        ok &= test_case("[Test 6] RGB Offset + Sharpness (+32) + Mosaic (2x2)...", dma, ctrl, src, dst, &t6);
        ok &= test_case("[Test 7] 9x9 Local Mesh Warp (FLAGS[3]=1, 81 ctrl pts)...", dma, ctrl, src, dst, &t7);
        ok &= test_case("[Test 8] All-Filters Bypass / Original Preview (FLAGS[2]=1)...", dma, ctrl, src, dst, &t8);
        ok &= test_case("[Test 9] Movable Ruler-Ticked XOR Guide (96, 160)...", dma, ctrl, src, dst, &t9);
        printf("\nSummary: %s\n", ok ? "ALL TESTS PASSED" : "ONE OR MORE TESTS FAILED");
        exit_code = ok ? 0 : 1;
    } else {
        (void)test_case("[Startup] Barrel-Camera Rectify (k1=-0.12) + Bilinear + XOR...", dma, ctrl, src, dst, &t5);
        AlignParams last_p;
        read_align_params(ctrl, &last_p);
        uint32_t prev_gpio = mmio_read(gpio, 0x00u);

        printf("\nInteractive Lab Ready (256x256 After-only HDMI):\n");
        printf("  DPPA Pane   : GridAligner Studio (9x9 Mesh Drag, Auto-Detect, Bypass, Filters)\n");
        printf("  GPIO B0..B5 : Run Test 1..6\n");
        printf("  GPIO B6     : Live Drive Video Mode (ON=Car-Nav Video, OFF=Calibration Still)\n");
        printf("  GPIO B7     : Run Test 7 (9x9 Mesh Demo)\n");

        uint32_t video_tick = 0u;
        bool prev_video = false;
        uint32_t last_src_seq = mmio_read(ctrl, CTRL_SRC_SEQ);
        char ev_path[64] = {0};
        int ev_fd = open_evdev_touch(ev_path, sizeof(ev_path));
        int ev_x = 128;
        int ev_y = 128;
        int ev_x_min = 0, ev_x_max = IMG_W - 1;
        int ev_y_min = 0, ev_y_max = IMG_H - 1;
        bool ev_dirty = false;

        if (ev_fd >= 0) {
            struct input_absinfo ax = {0}, ay = {0};
            if (ioctl(ev_fd, EVIOCGABS(ABS_X), &ax) == 0 && ax.maximum > ax.minimum) {
                ev_x_min = ax.minimum;
                ev_x_max = ax.maximum;
            }
            if (ioctl(ev_fd, EVIOCGABS(ABS_Y), &ay) == 0 && ay.maximum > ay.minimum) {
                ev_y_min = ay.minimum;
                ev_y_max = ay.maximum;
            }
            printf("  Touch Input : %s (Linux evdev ABS=[%d..%d]x[%d..%d] -> GUIDE_XY)\n",
                   ev_path, ev_x_min, ev_x_max, ev_y_min, ev_y_max);
        }

        while (g_running) {
            if (ev_fd >= 0) {
                struct input_event ev;
                while (read(ev_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_ABS && ev.code == ABS_X) {
                        ev_x = scale_evdev_axis(ev.value, ev_x_min, ev_x_max, IMG_W);
                        ev_dirty = true;
                    } else if (ev.type == EV_ABS && ev.code == ABS_Y) {
                        ev_y = scale_evdev_axis(ev.value, ev_y_min, ev_y_max, IMG_H);
                        ev_dirty = true;
                    } else if (ev.type == EV_SYN && ev.code == SYN_REPORT && ev_dirty) {
                        ev_dirty = false;
                        if (mmio_read(ctrl, CTRL_FLAGS) & FLAG_XOR_GUIDE) {
                            mmio_write(ctrl, CTRL_GUIDE_XY, ((uint32_t)ev_y << 16) | (uint32_t)ev_x);
                        }
                    }
                }
            }

            uint32_t cur_g = mmio_read(gpio, 0x00u);
            uint32_t rising = cur_g & ~prev_gpio;
            bool video_on = (cur_g & (1u << 6)) != 0u;
            prev_gpio = cur_g;

            if (rising & (1u << 0)) (void)test_case("[Test 1] Neutral Identity...", dma, ctrl, src, dst, &t1);
            if (rising & (1u << 1)) (void)test_case("[Test 2] Brown-Conrady k1/k2/k3...", dma, ctrl, src, dst, &t2);
            if (rising & (1u << 2)) (void)test_case("[Test 3] Lens-First + Keystone + Rot...", dma, ctrl, src, dst, &t3);
            if (rising & (1u << 3)) (void)test_irq_and_errors(dma, dst, uio_fd);
            if (rising & (1u << 4)) (void)test_case("[Test 5] XOR Crosshair Guide...", dma, ctrl, src, dst, &t5);
            if (rising & (1u << 5)) (void)test_case("[Test 6] RGB + Sharpness + Mosaic...", dma, ctrl, src, dst, &t6);
            if (rising & (1u << 7)) (void)test_case("[Test 7] 9x9 Local Mesh Warp...", dma, ctrl, src, dst, &t7);

            if (video_on != prev_video) {
                prev_video = video_on;
                if (video_on) {
                    printf("[Video Mode] ON  — Live Drive View (keeping current align_ctrl0 RTL params)\n");
                } else {
                    printf("[Video Mode] OFF — Calibration Still Image\n");
                    uint32_t mm = 0;
                    (void)run_rectify_frame(dma, ctrl, src, dst, &mm);
                }
            }

            AlignParams cur_p;
            read_align_params(ctrl, &cur_p);
            bool ext_src = (cur_p.flags & FLAG_EXT_SRC) != 0u;
            uint32_t cur_src_seq = mmio_read(ctrl, CTRL_SRC_SEQ);
            uint32_t cur_src_frame = clamp_clip_frame(&g_builtin_clip, mmio_read(ctrl, CTRL_SRC_FRAME));
            bool ext_updated = ext_src && (cur_src_seq != last_src_seq);
            bool frame_changed = !video_on && !ext_src && (cur_src_frame != g_last_src_frame);
            bool params_changed = !params_equal(&cur_p, &last_p);
            if (params_changed || ext_updated || frame_changed) {
                last_p = cur_p;
                if (!video_on) usleep(5000);
                uint32_t mm = 0;
                if (video_on && !ext_src) {
                    if (run_rectify_frame_ex(dma, ctrl, src, dst, true, video_tick++, false, &mm)) {
                        printf("[RTL Update] (video) k1=%.4f rot=%d flags=0x%X mos=%u\n",
                               cur_p.k1_q16 / 65536.0, cur_p.rot_deg, cur_p.flags, cur_p.mosaic);
                    }
                } else if (video_on && ext_src) {
                    /* External video playback: preserve src_mem uploaded by browser & skip CPU verify loop */
                    if (run_rectify_frame_ex(dma, ctrl, src, dst, false, 0u, false, &mm) && params_changed) {
                        printf("[RTL Update] (ext_video) k1=%.4f rot=%d flags=0x%X mos=%u\n",
                               cur_p.k1_q16 / 65536.0, cur_p.rot_deg, cur_p.flags, cur_p.mosaic);
                    }
                } else {
                    if (run_rectify_frame(dma, ctrl, src, dst, &mm)) {
                        if (ext_updated) {
                            printf("[RTL Update] (ext_img) k1=%.4f k2=%.4f k3=%.4f ks=(%.3f,%.3f) rot=%d rgb=(%+d,%+d,%+d) sh=%d mos=%u flags=0x%X\n",
                                   cur_p.k1_q16 / 65536.0, cur_p.k2_q16 / 65536.0, cur_p.k3_q16 / 65536.0,
                                   cur_p.ks_x_q12 / 4096.0, cur_p.ks_y_q12 / 4096.0, cur_p.rot_deg,
                                   cur_p.off_r, cur_p.off_g, cur_p.off_b, cur_p.sharpness, cur_p.mosaic, cur_p.flags);
                        } else if (frame_changed) {
                            printf("[RTL Update] (frame=%u) k1=%.4f k2=%.4f k3=%.4f ks=(%.3f,%.3f) rot=%d rgb=(%+d,%+d,%+d) sh=%d mos=%u flags=0x%X\n",
                                   cur_src_frame,
                                   cur_p.k1_q16 / 65536.0, cur_p.k2_q16 / 65536.0, cur_p.k3_q16 / 65536.0,
                                   cur_p.ks_x_q12 / 4096.0, cur_p.ks_y_q12 / 4096.0, cur_p.rot_deg,
                                   cur_p.off_r, cur_p.off_g, cur_p.off_b, cur_p.sharpness, cur_p.mosaic, cur_p.flags);
                        } else {
                            printf("[RTL Update] k1=%.4f k2=%.4f k3=%.4f ks=(%.3f,%.3f) rot=%d rgb=(%+d,%+d,%+d) sh=%d mos=%u flags=0x%X\n",
                                   cur_p.k1_q16 / 65536.0, cur_p.k2_q16 / 65536.0, cur_p.k3_q16 / 65536.0,
                                   cur_p.ks_x_q12 / 4096.0, cur_p.ks_y_q12 / 4096.0, cur_p.rot_deg,
                                   cur_p.off_r, cur_p.off_g, cur_p.off_b, cur_p.sharpness, cur_p.mosaic, cur_p.flags);
                        }
                    } else {
                        printf("[RTL Update] FAIL (mismatches=%u)\n", mm);
                    }
                }
                last_src_seq = mmio_read(ctrl, CTRL_SRC_SEQ);
            } else if (video_on && !ext_src) {
                uint32_t mm = 0;
                (void)run_rectify_frame_ex(dma, ctrl, src, dst, true, video_tick++, false, &mm);
                last_src_seq = mmio_read(ctrl, CTRL_SRC_SEQ);
            } else if (!ext_src) {
                last_src_seq = cur_src_seq;
            }
            usleep(video_on ? 8000 : 50000);
        }
        if (ev_fd >= 0) close(ev_fd);
    }

    free_gar1_clip(&g_builtin_clip);
    munmap((void *)src, g_src_size);
    munmap((void *)gpio, gpio_size);
    munmap((void *)dma, dma_size);
    munmap((void *)ctrl, ctrl_size);
    munmap((void *)dst, g_dst_size);
    if (gpio_fd >= 0) close(gpio_fd);
    if (dma_fd >= 0)  close(dma_fd);
    if (ctrl_fd >= 0) close(ctrl_fd);
    if (uart_fd >= 0) close(uart_fd);
    return exit_code;
}
