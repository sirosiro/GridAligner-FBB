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
#define SRC_MEM_BASE 0x40000000u
#define SRC_MEM_SIZE 0x4000u
#define GPIO_BASE    0x40004000u
#define GPIO_SIZE    0x1000u
#define DMA_BASE     0x40005000u
#define DMA_SIZE     0x1000u
#define CTRL_BASE    0x40007000u
#define CTRL_SIZE    0x1000u
#define DST_MEM_BASE 0x40010000u
#define DST_MEM_SIZE 0x4000u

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

#define FLAG_BILINEAR  (1u << 0)
#define FLAG_XOR_GUIDE (1u << 1)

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

#define IMG_W      64
#define IMG_H      64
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
} AlignParams;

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

/* Exact fixed-point reference matching vfpga_top.v (Lens-Correction-First) */
static uint32_t expected_rectify_pixel(const volatile uint32_t *src, int x, int y, const AlignParams *p) {
    int64_t nx0 = (int64_t)(x - 32) * 32;
    int64_t ny0 = (int64_t)(y - 32) * 32;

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

    /* Back to Q8 pixel coordinates */
    int64_t u_q8 = (nx3 + 1024) * 8;
    int64_t v_q8 = (ny3 + 1024) * 8;
    int64_t u0_s = u_q8 >> 8;
    int64_t v0_s = v_q8 >> 8;
    uint8_t fu = (uint8_t)(u_q8 & 0xFF);
    uint8_t fv = (uint8_t)(v_q8 & 0xFF);

    bool in_bounds = (u0_s >= 0 && u0_s < IMG_W && v0_s >= 0 && v0_s < IMG_H);
    uint32_t m_mask = (p->mosaic == 0u) ? 0x3Fu :
                      (p->mosaic == 1u) ? 0x3Eu :
                      (p->mosaic == 2u) ? 0x3Cu :
                      (p->mosaic == 3u) ? 0x38u : 0x30u;
    int u0 = (int)((uint32_t)u0_s & m_mask);
    int v0 = (int)((uint32_t)v0_s & m_mask);
    int u1 = (u0 == 63) ? 63 : (u0 + 1);
    int v1 = (v0 == 63) ? 63 : (v0 + 1);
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

    if ((p->flags & FLAG_XOR_GUIDE) && (x == 32 || y == 32)) {
        rgb_px = (rgb_px & 0xFF000000u) | ((rgb_px & 0x00FFFFFFu) ^ 0x00FFFFFFu);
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
    usleep(8000);
}

static bool params_equal(const AlignParams *a, const AlignParams *b) {
    return a->k1_q16 == b->k1_q16 && a->k2_q16 == b->k2_q16 &&
           a->k3_q16 == b->k3_q16 && a->ks_x_q12 == b->ks_x_q12 &&
           a->ks_y_q12 == b->ks_y_q12 && a->rot_deg == b->rot_deg &&
           a->flags == b->flags && a->off_r == b->off_r &&
           a->off_g == b->off_g && a->off_b == b->off_b &&
           a->sharpness == b->sharpness && a->mosaic == b->mosaic;
}

/* Procedural car-navigation / dashcam drive frame (64x64 XRGB32) */
static void generate_drive_frame(volatile uint32_t *src_buf, uint32_t tick) {
    const int horizon = 28;
    /* Gentle periodic road curve (-8..+8 pixels at horizon) */
    int phase = (int)(tick % 64u);
    int tri = (phase < 32) ? (phase - 16) : (48 - phase); /* -16..+16 */
    int curve_h = tri / 2;                               /* -8..+8 */

    /* Moving cloud position */
    int cloud_x = (int)((tick * 1u) % 80u) - 8;

    /* Moving car ahead oscillating slightly along distance and lane */
    int car_y = horizon + 10 + ((phase < 32) ? (phase / 4) : ((64 - phase) / 4));
    int car_t = (car_y - horizon) * 100 / (IMG_H - 1 - horizon);
    int car_cx = 32 + (curve_h * (100 - car_t) * (100 - car_t)) / 10000 - 3;

    for (int y = 0; y < IMG_H; y++) {
        if (y < horizon) {
            /* Twilight sky gradient */
            uint32_t r = (uint32_t)(18 + (y * 2));
            uint32_t g = (uint32_t)(38 + (y * 4));
            uint32_t b = (uint32_t)(85 + (y * 5));
            if (r > 255u) r = 255u;
            if (g > 255u) g = 255u;
            if (b > 255u) b = 255u;
            for (int x = 0; x < IMG_W; x++) {
                uint32_t pr = r, pg = g, pb = b;
                /* Soft sunlit clouds */
                if (y >= 8 && y <= 12 && x >= cloud_x && x <= cloud_x + 11) {
                    pr = 185u; pg = 210u; pb = 235u;
                }
                /* Distant mountain ridge */
                int mx = (x + (int)(tick / 4u)) % 64;
                int ridge = horizon - 4 - ((mx < 32) ? (mx / 6) : ((64 - mx) / 6));
                if (y >= ridge) {
                    pr = 32u; pg = 58u; pb = 84u;
                }
                src_buf[y * IMG_W + x] = (pr << 16) | (pg << 8) | pb;
            }
        } else {
            int depth = y - horizon;                       /* 0..35 */
            int t = (depth * 100) / (IMG_H - 1 - horizon); /* 0..100 */
            int inv_t = 100 - t;
            int road_cx = 32 + (curve_h * inv_t * inv_t) / 10000;
            int half_w = 4 + (depth * 27) / 35;            /* 4..31 */
            int road_l = road_cx - half_w;
            int road_r = road_cx + half_w;

            /* Scrolling lane dash & roadside markers */
            int persp_z = (1600 / (depth + 4)) + (int)(tick * 4u);
            bool dash_on = ((persp_z >> 3) & 1) == 0;
            bool bollard_on = ((persp_z >> 4) & 1) == 0;
            bool grass_stripe = ((persp_z >> 3) & 1) == 0;

            for (int x = 0; x < IMG_W; x++) {
                uint32_t r, g, b;
                if (x >= road_l && x <= road_r) {
                    /* Asphalt road with subtle perspective shading */
                    uint32_t shade = (uint32_t)(42 + (depth / 2));
                    r = shade; g = shade + 4u; b = shade + 10u;

                    /* Outer white/cyan lane lines */
                    if (x == road_l || x == road_l + 1 || x == road_r || x == road_r - 1) {
                        r = 210u; g = 235u; b = 245u;
                    }
                    /* Animated dashed yellow center line */
                    else if (dash_on && (x == road_cx || (depth > 18 && x == road_cx - 1))) {
                        r = 245u; g = 205u; b = 45u;
                    }
                } else {
                    /* Ground terrain with moving speed bands */
                    if (grass_stripe) {
                        r = 24u; g = 92u; b = 62u;
                    } else {
                        r = 18u; g = 74u; b = 50u;
                    }
                    /* Roadside guide bollards */
                    if (bollard_on && (x == road_l - 3 || x == road_r + 3) && depth > 2) {
                        r = 235u; g = 245u; b = 255u;
                    }
                }

                /* Lead car ahead with glowing red taillights */
                if (y >= car_y - 4 && y <= car_y && x >= car_cx - 4 && x <= car_cx + 4) {
                    if (y == car_y - 4 || y == car_y - 3) {
                        r = 70u; g = 140u; b = 210u; /* blue car cabin */
                    } else {
                        r = 170u; g = 185u; b = 205u; /* metallic body */
                    }
                    if (y == car_y - 1 && (x == car_cx - 3 || x == car_cx + 3)) {
                        r = 255u; g = 45u; b = 40u; /* red taillight */
                    }
                }

                src_buf[y * IMG_W + x] = (r << 16) | (g << 8) | b;
            }
        }
    }
}

static void generate_checker_grid_image(volatile uint32_t *src_buf) {
    for (int y = 0; y < IMG_H; y++) {
        for (int x = 0; x < IMG_W; x++) {
            bool checker = (((x / 8) + (y / 8)) & 1) != 0;
            uint32_t r = checker ? 205u : 38u;
            uint32_t g = checker ? 215u : 52u;
            uint32_t b = checker ? 225u : 72u;
            /* Colored calibration frame border */
            if (x < 2 || x >= IMG_W - 2 || y < 2 || y >= IMG_H - 2) {
                r = 35u; g = 175u; b = 235u;
            }
            /* Center bullseye ring */
            int dx = x - 32, dy = y - 32;
            int d2 = dx * dx + dy * dy;
            if (d2 >= 110 && d2 <= 165) {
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

static int write_hdmi_bmp(const volatile uint32_t *src_buf, const volatile uint32_t *dst_buf) {
    const int scale = 2, div_w = 16, panel_w = IMG_W * scale;
    const int out_w = panel_w * 2 + div_w, out_h = IMG_H * scale;
    const uint32_t row_bytes = (uint32_t)(out_w * 3);
    const uint32_t pix_bytes = row_bytes * (uint32_t)out_h;

    FILE *fp = fopen(HDMI_BMP_TMP, "wb");
    if (!fp) return -1;

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    write_le32(&hdr[2], 54u + pix_bytes);
    write_le32(&hdr[10], 54u);
    write_le32(&hdr[14], 40u);
    write_le32(&hdr[18], (uint32_t)out_w);
    write_le32(&hdr[22], (uint32_t)out_h);
    write_le16(&hdr[26], 1u);
    write_le16(&hdr[28], 24u);
    write_le32(&hdr[34], pix_bytes);
    if (fwrite(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        return -1;
    }

    uint8_t row[272 * 3];
    for (int y = out_h - 1; y >= 0; y--) {
        int sy = y / scale;
        for (int x = 0; x < out_w; x++) {
            uint8_t r, g, b;
            if (x < panel_w) {
                uint32_t px = src_buf[sy * IMG_W + (x / scale)];
                r = (uint8_t)((px >> 16) & 0xFFu); g = (uint8_t)((px >> 8) & 0xFFu); b = (uint8_t)(px & 0xFFu);
            } else if (x < panel_w + div_w) {
                r = 0x1E; g = 0x29; b = 0x3B;
            } else {
                uint32_t px = dst_buf[sy * IMG_W + ((x - panel_w - div_w) / scale)];
                r = (uint8_t)((px >> 16) & 0xFFu); g = (uint8_t)((px >> 8) & 0xFFu); b = (uint8_t)(px & 0xFFu);
            }
            row[x * 3 + 0] = b; row[x * 3 + 1] = g; row[x * 3 + 2] = r;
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
    for (int i = 0; i < 2000; i++) {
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

static bool run_rectify_frame_ex(volatile uint32_t *dma, volatile uint32_t *ctrl,
                                 volatile uint32_t *src, volatile uint32_t *dst,
                                 bool is_video, uint32_t video_tick,
                                 bool verify_pixels, uint32_t *out_mismatches) {
    AlignParams p;
    read_align_params(ctrl, &p);

    if (axi_dma_soft_reset(dma) != 0) return false;
    if (is_video) {
        generate_drive_frame(src, video_tick);
    } else {
        generate_checker_grid_image(src);
    }
    for (uint32_t i = 0; i < IMG_PIXELS; i++) dst[i] = 0u;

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
    return (write_hdmi_bmp(src, dst) == 0);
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
    printf("  [PASS] 4096 pixels matched RTL bit-for-bit -> %s updated\n", HDMI_BMP_PATH);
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
        if (poll(&pfd, 1, 2000) <= 0 || read(uio_fd, &irq_cnt, sizeof(irq_cnt)) != (ssize_t)sizeof(irq_cnt)) {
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

    const AlignParams t1 = { 0, 0, 0, 0, 0, 0, FLAG_BILINEAR, 0, 0, 0, 0, 0u };
    const AlignParams t2 = { 16384, -4096, 1024, 0, 0, 0, FLAG_BILINEAR, 0, 0, 0, 0, 0u }; /* k1=+0.25, k2=-0.0625, k3=+0.0156 */
    const AlignParams t3 = { 13107, 0, 0, 614, -410, 18, FLAG_BILINEAR, 0, 0, 0, 0, 0u };   /* Lens-First + KS + rot=18 */
    const AlignParams t5 = { 13107, 0, 0, 0, 0, 0, FLAG_BILINEAR | FLAG_XOR_GUIDE, 0, 0, 0, 0, 0u };
    const AlignParams t6 = { 13107, 0, 0, 0, 0, 0, FLAG_BILINEAR | FLAG_XOR_GUIDE, 32, -16, 12, 32, 1u }; /* RGB + Sharp + 2x2 Mosaic */

    printf("============================================================\n");
    printf("  GridAligner-FBB: 01_lens_mesh_rectify\n");
    printf("  k1/k2/k3 -> Keystone -> Rot -> Mosaic -> Bilerp -> Sharp -> RGB\n");
    printf("============================================================\n");

    int exit_code = 0;
    if (batch_mode) {
        bool ok = true;
        ok &= test_case("[Test 1] Neutral Identity Pass-Through (Bilinear ON)...", dma, ctrl, src, dst, &t1);
        ok &= test_case("[Test 2] Brown-Conrady Lens Correction (k1/k2/k3 Q1.16)...", dma, ctrl, src, dst, &t2);
        ok &= test_case("[Test 3] Lens-First + Keystone X/Y + Rotation (Bilinear)...", dma, ctrl, src, dst, &t3);
        ok &= test_irq_and_errors(dma, dst, uio_fd);
        ok &= test_case("[Test 5] XOR Crosshair Guide Overlay (FLAGS[1]=1)...", dma, ctrl, src, dst, &t5);
        ok &= test_case("[Test 6] RGB Offset + Sharpness (+32) + Mosaic (2x2)...", dma, ctrl, src, dst, &t6);
        printf("\nSummary: %s\n", ok ? "ALL TESTS PASSED" : "ONE OR MORE TESTS FAILED");
        exit_code = ok ? 0 : 1;
    } else {
        /* Show a compelling Lens-Correction-First + XOR Guide demo immediately on startup */
        (void)test_case("[Startup] Lens-First (k1=+0.20) + Bilinear + XOR Guide...", dma, ctrl, src, dst, &t5);
        AlignParams last_p;
        read_align_params(ctrl, &last_p);
        uint32_t prev_gpio = mmio_read(gpio, 0x00u);

        printf("\nInteractive Lab Ready:\n");
        printf("  DPPA Pane   : GridAligner Controls (k1/k2/k3, KS, Rot, RGB, Sharp, Mosaic, Bilinear, XOR)\n");
        printf("  GPIO B0..B5 : Run Test 1..6\n");
        printf("  GPIO B6     : Live Drive Video Mode (ON=Car-Nav Video, OFF=Calibration Still)\n");

        uint32_t video_tick = 0u;
        bool prev_video = false;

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
            bool params_changed = !params_equal(&cur_p, &last_p);
            if (params_changed) {
                last_p = cur_p;
                usleep(5000); /* Let sim_main latch updated registers */
                uint32_t mm = 0;
                if (video_on) {
                    if (run_rectify_frame_ex(dma, ctrl, src, dst, true, video_tick++, false, &mm)) {
                        printf("[RTL Update] (video) k1=%.4f k2=%.4f k3=%.4f ks=(%.3f,%.3f) rot=%d rgb=(%+d,%+d,%+d) sh=%d mos=%u flags=0x%X\n",
                               cur_p.k1_q16 / 65536.0, cur_p.k2_q16 / 65536.0, cur_p.k3_q16 / 65536.0,
                               cur_p.ks_x_q12 / 4096.0, cur_p.ks_y_q12 / 4096.0, cur_p.rot_deg,
                               cur_p.off_r, cur_p.off_g, cur_p.off_b, cur_p.sharpness, cur_p.mosaic, cur_p.flags);
                    }
                } else {
                    if (run_rectify_frame(dma, ctrl, src, dst, &mm)) {
                        printf("[RTL Update] k1=%.4f k2=%.4f k3=%.4f ks=(%.3f,%.3f) rot=%d rgb=(%+d,%+d,%+d) sh=%d mos=%u flags=0x%X\n",
                               cur_p.k1_q16 / 65536.0, cur_p.k2_q16 / 65536.0, cur_p.k3_q16 / 65536.0,
                               cur_p.ks_x_q12 / 4096.0, cur_p.ks_y_q12 / 4096.0, cur_p.rot_deg,
                               cur_p.off_r, cur_p.off_g, cur_p.off_b, cur_p.sharpness, cur_p.mosaic, cur_p.flags);
                    } else {
                        printf("[RTL Update] FAIL (mismatches=%u)\n", mm);
                    }
                }
            } else if (video_on) {
                uint32_t mm = 0;
                (void)run_rectify_frame_ex(dma, ctrl, src, dst, true, video_tick++, false, &mm);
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
