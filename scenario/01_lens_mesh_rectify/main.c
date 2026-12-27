#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <termios.h>
#include <unistd.h>

/* Hardware Address Map (matching config.dts) */
#define GPIO_BASE    0x40004000u
#define GPIO_SIZE    0x1000u
#define DMA_BASE     0x40005000u
#define DMA_SIZE     0x1000u
#define CTRL_BASE    0x40007000u
#define CTRL_SIZE    0x1000u
#define SRC_MEM_BASE 0x40010000u
#define SRC_MEM_SIZE 0x40000u
#define DST_MEM_BASE 0x40050000u
#define DST_MEM_SIZE 0x40000u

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
    return base[offset / 4u];
}

static inline void mmio_write(volatile uint32_t *base, uint32_t offset, uint32_t value) {
    base[offset / 4u] = value;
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

/* Simulated wide-angle camera barrel distortion coefficient (Q1.16 = -0.12)
 * Input frames in src_mem have authentic outward-bulging barrel (fisheye) distortion,
 * so setting RTL K1_Q16 = -7864 (-0.12) rectifies curved lines back to dead straight! */
#define CAM_BARREL_K1      (-0.12)
#define CAM_BARREL_K1_Q16  (-7864)

/* Simple dependency-free Newton-Raphson sqrt for double (no -lm needed) */
static double d_sqrt(double v) {
    if (v <= 0.0) return 0.0;
    double x = v > 1.0 ? v : 1.0;
    for (int i = 0; i < 16; i++) {
        x = 0.5 * (x + v / x);
    }
    return x;
}

/* Invert radial distortion r_out * (1 + k1 * r_out^2) = r_src via monotone bisection */
static void barrel_unmap_norm(double sx, double sy, double k1, double *ox, double *oy) {
    double r2_s = sx * sx + sy * sy;
    if (r2_s < 1e-12 || k1 == 0.0) {
        *ox = sx;
        *oy = sy;
        return;
    }
    double r_s = d_sqrt(r2_s);
    double hi = (k1 < 0.0) ? d_sqrt(-1.0 / (3.0 * k1)) : (r_s + 0.5);
    double lo = 0.0;
    double r_max = hi * (1.0 + k1 * hi * hi);
    double r;
    if (k1 < 0.0 && r_s >= r_max) {
        r = hi;
    } else {
        for (int i = 0; i < 24; i++) {
            double mid = 0.5 * (lo + hi);
            double f = mid * (1.0 + k1 * mid * mid);
            if (f < r_s) lo = mid;
            else         hi = mid;
        }
        r = 0.5 * (lo + hi);
    }
    double scale = r / r_s;
    *ox = sx * scale;
    *oy = sy * scale;
}

/* Procedural car-navigation / dashcam drive frame (256x256 XRGB32) with wide-angle barrel distortion */
static uint32_t sample_ideal_drive_pixel(int x, int y, uint32_t tick) {
    const int horizon = 112;
    int phase = (int)(tick % 64u);
    int tri = (phase < 32) ? (phase - 16) : (48 - phase); /* -16..+16 */
    int curve_h = tri * 2;                               /* -32..+32 */

    int cloud_x = (int)((tick * 4u) % 320u) - 32;
    int car_y = horizon + 40 + ((phase < 32) ? phase : (64 - phase));
    int car_t = (car_y - horizon) * 100 / (IMG_H - 1 - horizon);
    int car_cx = 128 + (curve_h * (100 - car_t) * (100 - car_t)) / 10000 - 12;

    if (y < horizon) {
        int yc = y < 0 ? 0 : y;
        uint32_t r = (uint32_t)(18 + (yc / 2));
        uint32_t g = (uint32_t)(38 + yc);
        uint32_t b = (uint32_t)(85 + (yc * 5) / 4);
        if (r > 255u) r = 255u;
        if (g > 255u) g = 255u;
        if (b > 255u) b = 255u;
        if (yc >= 32 && yc <= 48 && x >= cloud_x && x <= cloud_x + 44) {
            r = 185u; g = 210u; b = 235u;
        }
        int mx = ((x + (int)tick) % 256 + 256) % 256;
        int ridge = horizon - 16 - ((mx < 128) ? (mx / 6) : ((256 - mx) / 6));
        if (yc >= ridge) {
            r = 32u; g = 58u; b = 84u;
        }
        return (r << 16) | (g << 8) | b;
    }

    int depth = y - horizon;
    if (depth > IMG_H - 1 - horizon) depth = IMG_H - 1 - horizon;
    int t = (depth * 100) / (IMG_H - 1 - horizon);
    int inv_t = 100 - t;
    int road_cx = 128 + (curve_h * inv_t * inv_t) / 10000;
    int half_w = 16 + (depth * 108) / 143;
    int road_l = road_cx - half_w;
    int road_r = road_cx + half_w;

    int persp_z = (6400 / (depth + 16)) + (int)(tick * 16u);
    bool dash_on = ((persp_z >> 5) & 1) == 0;
    bool bollard_on = ((persp_z >> 6) & 1) == 0;
    bool grass_stripe = ((persp_z >> 5) & 1) == 0;

    uint32_t r, g, b;
    if (x >= road_l && x <= road_r) {
        uint32_t shade = (uint32_t)(42 + (depth / 8));
        r = shade; g = shade + 4u; b = shade + 10u;
        if (x <= road_l + 5 || x >= road_r - 5) {
            r = 210u; g = 235u; b = 245u;
        } else if (dash_on && x >= road_cx - 2 && x <= road_cx + 2) {
            r = 245u; g = 205u; b = 45u;
        }
    } else {
        if (grass_stripe) {
            r = 24u; g = 92u; b = 62u;
        } else {
            r = 18u; g = 74u; b = 50u;
        }
        if (bollard_on && depth > 8 &&
            ((x >= road_l - 12 && x <= road_l - 9) ||
             (x >= road_r + 9 && x <= road_r + 12))) {
            r = 235u; g = 245u; b = 255u;
        }
    }

    if (y >= car_y - 16 && y <= car_y && x >= car_cx - 16 && x <= car_cx + 16) {
        if (y <= car_y - 9) {
            r = 70u; g = 140u; b = 210u;
        } else {
            r = 170u; g = 185u; b = 205u;
        }
        if (y >= car_y - 6 && y <= car_y - 2 &&
            ((x >= car_cx - 14 && x <= car_cx - 9) ||
             (x >= car_cx + 9 && x <= car_cx + 14))) {
            r = 255u; g = 45u; b = 40u;
        }
    }
    return (r << 16) | (g << 8) | b;
}

static void generate_drive_frame(volatile uint32_t *src_buf, uint32_t tick) {
    for (int y = 0; y < IMG_H; y++) {
        double sy = (double)(y - 128) / 128.0;
        for (int x = 0; x < IMG_W; x++) {
            double sx = (double)(x - 128) / 128.0;
            double ox, oy;
            barrel_unmap_norm(sx, sy, CAM_BARREL_K1, &ox, &oy);
            int ix = (int)(ox * 128.0 + 128.5);
            int iy = (int)(oy * 128.0 + 128.5);
            src_buf[y * IMG_W + x] = sample_ideal_drive_pixel(ix, iy, tick);
        }
    }
}

/* 256x256 calibration checkerboard pre-distorted with wide-angle barrel distortion (k1=+0.16)
 * so Bypass ON shows the curved camera image and RTL k1=+0.16 rectifies it back to straight! */
static void generate_checker_grid_image(volatile uint32_t *src_buf) {
    for (int y = 0; y < IMG_H; y++) {
        double sy = (double)(y - 128) / 128.0;
        for (int x = 0; x < IMG_W; x++) {
            double sx = (double)(x - 128) / 128.0;
            double ox, oy;
            barrel_unmap_norm(sx, sy, CAM_BARREL_K1, &ox, &oy);
            int ix = (int)(ox * 128.0 + 128.5);
            int iy = (int)(oy * 128.0 + 128.5);

            bool checker = ((((ix >> 5) + (iy >> 5)) & 1) != 0);
            uint32_t r = checker ? 205u : 38u;
            uint32_t g = checker ? 215u : 52u;
            uint32_t b = checker ? 225u : 72u;
            /* Colored calibration frame inset inside ideal space so curves stay fully visible */
            if (ix >= 24 && ix <= 231 && iy >= 24 && iy <= 231) {
                if (ix < 29 || ix > 226 || iy < 29 || iy > 226) {
                    r = 35u; g = 175u; b = 235u;
                }
            }
            /* Center bullseye ring */
            int dx = ix - 128, dy = iy - 128;
            int d2 = dx * dx + dy * dy;
            if (d2 >= 1800 && d2 <= 2600) {
                r = 240u; g = 140u; b = 50u;
            }
            src_buf[y * IMG_W + x] = (r << 16) | (g << 8) | b;
        }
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

static SrcKind g_src_kind = SRC_KIND_NONE;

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
        generate_drive_frame(src, video_tick);
        g_src_kind = SRC_KIND_VIDEO;
        (void)bump_src_seq(ctrl);
    } else if (g_src_kind != SRC_KIND_BUILTIN) {
        /* Generate built-in calibration checkerboard once until source mode changes */
        generate_checker_grid_image(src);
        g_src_kind = SRC_KIND_BUILTIN;
        (void)bump_src_seq(ctrl);
    }
    memset((void *)dst, 0, IMG_BYTES);

    mmio_write(dma, S2MM_DMACR, DMACR_RS | DMACR_IOC_IRQEN);
    mmio_write(dma, S2MM_DA, DST_MEM_BASE);
    mmio_write(dma, S2MM_LENGTH, IMG_BYTES);

    mmio_write(dma, MM2S_DMACR, DMACR_RS | DMACR_IOC_IRQEN);
    mmio_write(dma, MM2S_SA, SRC_MEM_BASE);
    mmio_write(dma, MM2S_LENGTH, IMG_BYTES);

    uint32_t mm2s_sr = 0, s2mm_sr = 0;
    if (poll_channel_done(dma, MM2S_DMASR, DMASR_IOC_IRQ | DMASR_ERR_MASK, &mm2s_sr) != 0 ||
        poll_channel_done(dma, S2MM_DMASR, DMASR_IOC_IRQ | DMASR_ERR_MASK, &s2mm_sr) != 0) {
        return false;
    }
    mmio_write(dma, MM2S_DMASR, DMASR_IOC_IRQ);
    mmio_write(dma, S2MM_DMASR, DMASR_IOC_IRQ);
    if ((mm2s_sr | s2mm_sr) & DMASR_ERR_MASK) return false;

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
    mmio_write(dma, S2MM_DMACR, DMACR_RS | DMACR_IOC_IRQEN);
    mmio_write(dma, S2MM_DA, DST_MEM_BASE);
    mmio_write(dma, S2MM_LENGTH, IMG_BYTES);
    mmio_write(dma, MM2S_DMACR, DMACR_RS | DMACR_IOC_IRQEN);
    mmio_write(dma, MM2S_SA, SRC_MEM_BASE);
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

static void *map_region(int fd, off_t phys_addr, size_t size) {
    void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, phys_addr);
    return (ptr == MAP_FAILED) ? NULL : ptr;
}

int main(int argc, char **argv) {
    bool batch_mode = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--batch") == 0) batch_mode = true;
    }
    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    int uart_fd = batch_mode ? -1 : setup_uart_console();
    int mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (mem_fd < 0) { perror("open(/dev/mem)"); return 1; }

    volatile uint32_t *src  = (volatile uint32_t *)map_region(mem_fd, SRC_MEM_BASE, SRC_MEM_SIZE);
    volatile uint32_t *gpio = (volatile uint32_t *)map_region(mem_fd, GPIO_BASE, GPIO_SIZE);
    volatile uint32_t *dma  = (volatile uint32_t *)map_region(mem_fd, DMA_BASE, DMA_SIZE);
    volatile uint32_t *ctrl = (volatile uint32_t *)map_region(mem_fd, CTRL_BASE, CTRL_SIZE);
    volatile uint32_t *dst  = (volatile uint32_t *)map_region(mem_fd, DST_MEM_BASE, DST_MEM_SIZE);
    if (!src || !gpio || !dma || !ctrl || !dst) {
        fprintf(stderr, "Failed to mmap virtual FPGA regions\n");
        close(mem_fd);
        return 1;
    }

    int uio_fd = open("/dev/uio0", O_RDWR);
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
    t5.k1_q16 = CAM_BARREL_K1_Q16; /* Matches simulated wide-angle camera barrel distortion -> dead straight! */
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

        while (g_running) {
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
            bool ext_updated = ext_src && (cur_src_seq != last_src_seq);
            bool params_changed = !params_equal(&cur_p, &last_p);
            if (params_changed || ext_updated) {
                last_p = cur_p;
                usleep(5000);
                uint32_t mm = 0;
                if (video_on && !ext_src) {
                    if (run_rectify_frame_ex(dma, ctrl, src, dst, true, video_tick++, false, &mm)) {
                        printf("[RTL Update] (video) k1=%.4f rot=%d flags=0x%X mos=%u\n",
                               cur_p.k1_q16 / 65536.0, cur_p.rot_deg, cur_p.flags, cur_p.mosaic);
                    }
                } else {
                    if (run_rectify_frame(dma, ctrl, src, dst, &mm)) {
                        printf("[RTL Update]%s k1=%.4f k2=%.4f k3=%.4f ks=(%.3f,%.3f) rot=%d rgb=(%+d,%+d,%+d) sh=%d mos=%u flags=0x%X\n",
                               ext_updated ? " (ext_img)" : "",
                               cur_p.k1_q16 / 65536.0, cur_p.k2_q16 / 65536.0, cur_p.k3_q16 / 65536.0,
                               cur_p.ks_x_q12 / 4096.0, cur_p.ks_y_q12 / 4096.0, cur_p.rot_deg,
                               cur_p.off_r, cur_p.off_g, cur_p.off_b, cur_p.sharpness, cur_p.mosaic, cur_p.flags);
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
            usleep(50000);
        }
    }

    if (uio_fd >= 0) close(uio_fd);
    munmap((void *)src, SRC_MEM_SIZE);
    munmap((void *)gpio, GPIO_SIZE);
    munmap((void *)dma, DMA_SIZE);
    munmap((void *)ctrl, CTRL_SIZE);
    munmap((void *)dst, DST_MEM_SIZE);
    close(mem_fd);
    if (uart_fd >= 0) close(uart_fd);
    return exit_code;
}
