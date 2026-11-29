/*
 * omr_rknn.c —— 在 RK3566 上跑 OMR 检测：整页640 + 裁行分块640 + 整页1024(只捞谱号/休止/升降)
 *
 * 输入是 PPM(P6)（板上用 ffmpeg 转：ffmpeg -v error -i x.jpg -pix_fmt rgb24 x.ppm）
 * 输出是文本：每行 "<cls> <score> <x1> <y1> <x2> <y2>"（原图坐标），最后一行统计。
 *
 * 用法：
 *   ./omr_rknn model.rknn in.ppm out.txt [conf]      # 完整三路
 *   ./omr_rknn --selftest in.ppm                     # 只验谱表/分块（不需要 rknn 模型）
 *
 * 交叉编译（glibc aarch64，板上用 /opt/glibc 的 loader 跑，和 yolov5 demo 一样）：
 *   aarch64-linux-gnu-gcc -O2 -o omr_rknn omr_rknn.c -I. -L. -l:librknnrt.so -lm
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include "rknn_api.h"

#define IMG 640
#define MAX_BOX 4000
#define PAD_VAL 114

typedef struct { int cls; float score, x1, y1, x2, y2; } box_t;

static const char *NAMES[] = {"head_filled", "head_hollow", "beam", "rest", "clef_treble",
                              "clef_bass", "accidental", "fingering", "text", "staff_line"};
#define NCLS 10

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* ---------- PPM(P6) ---------- */
static unsigned char *load_ppm(const char *path, int *pw, int *ph) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "打不开 %s\n", path); return NULL; }
    char magic[3] = {0};
    int w = 0, h = 0, maxv = 0;
    if (fscanf(f, "%2s", magic) != 1 || strcmp(magic, "P6") != 0 ||
        fscanf(f, "%d %d %d", &w, &h, &maxv) != 3 || w <= 0 || h <= 0 || w > 6000 || h > 6000) {
        fprintf(stderr, "不是 P6 PPM\n"); fclose(f); return NULL;
    }
    fgetc(f);
    size_t n = (size_t)w * h * 3;
    unsigned char *px = malloc(n);
    if (!px || fread(px, 1, n, f) != n) { free(px); fclose(f); return NULL; }
    fclose(f);
    *pw = w; *ph = h;
    return px;
}

/* ---------- 裸 RGB（给板上 music_sheet.inc 用：ffmpeg -pix_fmt rgb24） ---------- */
static unsigned char *load_raw(const char *path, int w, int h) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "打不开 %s\n", path); return NULL; }
    size_t n = (size_t)w * h * 3;
    unsigned char *px = malloc(n);
    if (!px || fread(px, 1, n, f) != n) { free(px); fclose(f); return NULL; }
    fclose(f);
    return px;
}

/* ---------- Otsu + 谱线 ---------- */
typedef struct { int top, bot, sp; } staff_t;

static int otsu(const unsigned char *rgb, int w, int h) {
    long hist[256] = {0};
    for (int i = 0; i < w * h; i++) {
        int g = (rgb[i * 3] * 77 + rgb[i * 3 + 1] * 151 + rgb[i * 3 + 2] * 28) >> 8;
        hist[g]++;
    }
    long total = (long)w * h;
    double sum = 0;
    for (int i = 0; i < 256; i++) sum += (double)i * hist[i];
    double sumB = 0, wB = 0, best = -1;
    int thr = 128;
    for (int t = 0; t < 256; t++) {
        wB += hist[t];
        if (wB == 0) continue;
        double wF = total - wB;
        if (wF == 0) break;
        sumB += (double)t * hist[t];
        double mB = sumB / wB, mF = (sum - sumB) / wF;
        double v = wB * wF * (mB - mF) * (mB - mF);
        if (v > best) { best = v; thr = t; }
    }
    return thr;
}

static int find_staves(const unsigned char *rgb, int w, int h, staff_t *out, int maxo) {
    int thr = otsu(rgb, w, h);
    int *rowcnt = calloc((size_t)h, sizeof(int));
    for (int y = 0; y < h; y++) {
        const unsigned char *p = rgb + (size_t)y * w * 3;
        int c = 0;
        for (int x = 0; x < w; x++) {
            int g = (p[x * 3] * 77 + p[x * 3 + 1] * 151 + p[x * 3 + 2] * 28) >> 8;
            if (g <= thr) c++;
        }
        rowcnt[y] = c;
    }
    int lim = w * 35 / 100;
    if (lim < 30) lim = 30;
    int *line = calloc((size_t)h, sizeof(int));
    int nl = 0;
    for (int y = 0; y < h; y++) if (rowcnt[y] >= lim) line[nl++] = y;
    free(rowcnt);
    if (nl < 5) { free(line); return 0; }

    int *cen = calloc((size_t)nl, sizeof(int));
    int nc = 0;
    for (int i = 0; i < nl; i++) {
        int s = line[i], e = line[i];
        while (i + 1 < nl && line[i + 1] - e <= 2) e = line[++i];
        cen[nc++] = (s + e) / 2;
    }
    free(line);

    int ns = 0, i = 0;
    while (i + 4 < nc && ns < maxo) {
        int g[4];
        for (int k = 0; k < 4; k++) g[k] = cen[i + k + 1] - cen[i + k];
        int mn = g[0], mx = g[0];
        for (int k = 1; k < 4; k++) { if (g[k] < mn) mn = g[k]; if (g[k] > mx) mx = g[k]; }
        if (mn >= 3 && mx <= mn * 2 + 1) {
            out[ns].top = cen[i];
            out[ns].bot = cen[i + 4];
            out[ns].sp = (mn + mx) / 2;
            ns++;
            i += 5;
        } else i++;
    }
    free(cen);
    return ns;
}

/* ---------- 缩放/letterbox ---------- */
static void resize_into(const unsigned char *src, int sw, int sh,
                        unsigned char *dst, int dw, int dh) {
    for (int y = 0; y < dh; y++) {
        float fy = (y + 0.5f) * sh / dh - 0.5f;
        int y0 = (int)floorf(fy);
        float wy = fy - y0;
        int y1 = y0 + 1;
        if (y0 < 0) { y0 = 0; wy = 0; }
        if (y1 >= sh) { y1 = sh - 1; }
        for (int x = 0; x < dw; x++) {
            float fx = (x + 0.5f) * sw / dw - 0.5f;
            int x0 = (int)floorf(fx);
            float wx = fx - x0;
            int x1 = x0 + 1;
            if (x0 < 0) { x0 = 0; wx = 0; }
            if (x1 >= sw) { x1 = sw - 1; }
            for (int c = 0; c < 3; c++) {
                float a = src[((size_t)y0 * sw + x0) * 3 + c];
                float b = src[((size_t)y0 * sw + x1) * 3 + c];
                float d = src[((size_t)y1 * sw + x0) * 3 + c];
                float e = src[((size_t)y1 * sw + x1) * 3 + c];
                float v = (a * (1 - wx) + b * wx) * (1 - wy) + (d * (1 - wx) + e * wx) * wy;
                dst[((size_t)y * dw + x) * 3 + c] = (unsigned char)(v + 0.5f);
            }
        }
    }
}

/* 把原图的一块 (sx,sy,sw,sh) 缩放进 640x640 灰底画布，返回缩放比 */
static float letterbox(const unsigned char *img, int W, int H,
                       int sx, int sy, int sw, int sh, unsigned char *canvas) {
    memset(canvas, PAD_VAL, (size_t)IMG * IMG * 3);
    float sc = (float)IMG / (sw > sh ? sw : sh);
    int nw = (int)(sw * sc + 0.5f), nh = (int)(sh * sc + 0.5f);
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    if (nw > IMG) nw = IMG;
    if (nh > IMG) nh = IMG;
    unsigned char *tmp = malloc((size_t)nw * nh * 3);
    /* 先按行列取子图再缩放（避免整图拷贝） */
    unsigned char *sub = malloc((size_t)sw * sh * 3);
    for (int y = 0; y < sh; y++)
        memcpy(sub + (size_t)y * sw * 3, img + ((size_t)(sy + y) * W + sx) * 3, (size_t)sw * 3);
    resize_into(sub, sw, sh, tmp, nw, nh);
    for (int y = 0; y < nh; y++)
        memcpy(canvas + ((size_t)y * IMG) * 3, tmp + (size_t)y * nw * 3, (size_t)nw * 3);
    free(sub);
    free(tmp);
    return sc;
}

/* ---------- NMS ---------- */
static float iou(const box_t *a, const box_t *b) {
    float x1 = a->x1 > b->x1 ? a->x1 : b->x1;
    float y1 = a->y1 > b->y1 ? a->y1 : b->y1;
    float x2 = a->x2 < b->x2 ? a->x2 : b->x2;
    float y2 = a->y2 < b->y2 ? a->y2 : b->y2;
    if (x2 <= x1 || y2 <= y1) return 0;
    float inter = (x2 - x1) * (y2 - y1);
    float ua = (a->x2 - a->x1) * (a->y2 - a->y1) + (b->x2 - b->x1) * (b->y2 - b->y1) - inter;
    return ua > 0 ? inter / ua : 0;
}

static int nms(box_t *b, int n, float thr) {
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++)
            if (b[j].score > b[i].score) { box_t t = b[i]; b[i] = b[j]; b[j] = t; }
    char *dead = calloc((size_t)n, 1);
    int keep = 0;
    for (int i = 0; i < n; i++) {
        if (dead[i]) continue;
        b[keep++] = b[i];
        for (int j = i + 1; j < n; j++)
            if (!dead[j] && b[j].cls == b[i].cls && iou(&b[i], &b[j]) > thr) dead[j] = 1;
    }
    free(dead);
    return keep;
}

/* ---------- RKNN ---------- */
static rknn_context g_ctx;
static int g_in_w = IMG, g_in_h = IMG, g_ncls = NCLS, g_nanch = 8400;
static double g_npu_ms = 0;
static double g_lb_ms = 0;
static int g_npu_calls = 0;

static int rknn_open(const char *model) {
    FILE *f = fopen(model, "rb");
    if (!f) { fprintf(stderr, "打不开模型 %s\n", model); return -1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *data = malloc(sz);
    if (fread(data, 1, sz, f) != (size_t)sz) { fclose(f); free(data); return -1; }
    fclose(f);
    int ret = rknn_init(&g_ctx, data, sz, 0, NULL);
    free(data);
    if (ret != 0) { fprintf(stderr, "rknn_init 失败 %d\n", ret); return -1; }

    rknn_input_output_num io;
    if (rknn_query(g_ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io)) == 0)
        printf("rknn: in=%d out=%d\n", io.n_input, io.n_output);

    rknn_tensor_attr ia;
    memset(&ia, 0, sizeof(ia));
    ia.index = 0;
    if (rknn_query(g_ctx, RKNN_QUERY_INPUT_ATTR, &ia, sizeof(ia)) == 0) {
        if (ia.n_dims == 4) {
            g_in_h = ia.dims[1];
            g_in_w = ia.dims[2];
        }
        printf("rknn 输入 %dx%d fmt=%d type=%d\n", g_in_w, g_in_h, ia.fmt, ia.type);
    }
    rknn_tensor_attr oa;
    memset(&oa, 0, sizeof(oa));
    oa.index = 0;
    if (rknn_query(g_ctx, RKNN_QUERY_OUTPUT_ATTR, &oa, sizeof(oa)) == 0) {
        if (oa.n_dims == 3) {
            /* (1, 4+nc, anchors) */
            g_ncls = oa.dims[1] - 4;
            g_nanch = oa.dims[2];
        }
        printf("rknn 输出 dims=%d [%d,%d,%d] nc=%d anchors=%d\n",
               oa.n_dims, oa.n_dims > 0 ? oa.dims[1] : 0,
               oa.n_dims > 1 ? oa.dims[2] : 0, oa.n_dims > 2 ? oa.dims[3] : 0,
               g_ncls, g_nanch);
    }
    if (g_ncls != NCLS) {
        fprintf(stderr, "\n❌ 这个模型输出 %d 类（4+%d），程序按 %d 类解码 —— 多半是转错了 onnx"
                        "（旧的 5 类 best.onnx？）\n", g_ncls, g_ncls, NCLS);
        return -1;
    }
    if (g_in_w != IMG || g_in_h != IMG) {
        fprintf(stderr, "模型输入不是 %dx%d（是 %dx%d），这个程序按 640 写的\n",
                IMG, IMG, g_in_w, g_in_h);
        return -1;
    }
    return 0;
}

/* 跑一次 640x640 输入，把框写进 out（坐标为 640 空间） */
static int rknn_forward(const unsigned char *canvas, box_t *out, int maxo, float conf) {
    rknn_input in;
    memset(&in, 0, sizeof(in));
    in.index = 0;
    in.type = RKNN_TENSOR_UINT8;
    in.fmt = RKNN_TENSOR_NHWC;
    in.size = (uint32_t)(g_in_w * g_in_h * 3);
    in.buf = (void *)canvas;
    in.pass_through = 0;
    if (rknn_inputs_set(g_ctx, 1, &in) != 0) return -1;
    double t0 = now_ms();
    if (rknn_run(g_ctx, NULL) != 0) return -1;
    g_npu_ms += now_ms() - t0;
    g_npu_calls++;

    rknn_output o;
    memset(&o, 0, sizeof(o));
    o.index = 0;
    o.want_float = 1;
    if (rknn_outputs_get(g_ctx, 1, &o, NULL) != 0) return -1;
    float *p = (float *)o.buf;               /* (1, 4+nc, anchors) */
    /* 框坐标是归一化的（0~1）还是像素（0~640）？int8 必须用归一化版本
     * （否则概率和坐标共用 scale，概率会被舍成 0），这里自动判别。 */
    float bmax = 0;
    for (int c = 0; c < 4; c++)
        for (int a = 0; a < g_nanch; a++) {
            float v = fabsf(p[(size_t)c * g_nanch + a]);
            if (v > bmax) bmax = v;
        }
    float bscale = (bmax <= 4.0f) ? (float)IMG : 1.0f;
    if (getenv("DUMP")) {
        int tot = (4 + g_ncls) * g_nanch;
        float mn = p[0], mx = p[0], sum = 0;
        int nz = 0;
        for (int i = 0; i < tot; i++) {
            float v = p[i];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
            sum += v;
            if (v != 0) nz++;
        }
        /* 分类通道单独看一遍 */
        float cmn = p[4 * g_nanch], cmx = cmn;
        for (int c = 4; c < 4 + g_ncls; c++)
            for (int a = 0; a < g_nanch; a++) {
                float v = p[(size_t)c * g_nanch + a];
                if (v < cmn) cmn = v;
                if (v > cmx) cmx = v;
            }
        printf("[dump] 全部 %d 值: min=%.4f max=%.4f mean=%.4f 非零=%d | 分类通道 min=%.4f max=%.4f\n",
               tot, mn, mx, sum / tot, nz, cmn, cmx);
    }
    int n = 0;
    for (int a = 0; a < g_nanch && n < maxo; a++) {
        int best = -1;
        float bs = conf;
        for (int c = 0; c < g_ncls; c++) {
            float s = p[(size_t)(4 + c) * g_nanch + a];
            if (s > bs) { bs = s; best = c; }
        }
        if (best < 0) continue;
        float cx = p[0 * g_nanch + a] * bscale, cy = p[1 * g_nanch + a] * bscale;
        float w = p[2 * g_nanch + a] * bscale, h = p[3 * g_nanch + a] * bscale;
        out[n].cls = best;
        out[n].score = bs;
        out[n].x1 = cx - w * 0.5f;
        out[n].y1 = cy - h * 0.5f;
        out[n].x2 = cx + w * 0.5f;
        out[n].y2 = cy + h * 0.5f;
        n++;
    }
    rknn_outputs_release(g_ctx, 1, &o);
    return n;
}

/* 640 空间的框 → 原图坐标（tile 偏移 + 缩放） */
static void map_back(box_t *b, int n, float sc, int ox, int oy, box_t *dst, int *dn) {
    for (int i = 0; i < n && *dn < MAX_BOX; i++) {
        box_t t = b[i];
        t.x1 = t.x1 / sc + ox;
        t.y1 = t.y1 / sc + oy;
        t.x2 = t.x2 / sc + ox;
        t.y2 = t.y2 / sc + oy;
        if (t.x2 > t.x1 && t.y2 > t.y1) dst[(*dn)++] = t;
    }
}

int main(int argc, char **argv) {
    int self = (argc > 1 && !strcmp(argv[1], "--selftest"));
    /* 兼容模式：/opt/omr/omr_detect model.rknn raw.rgb W H conf
     * （板上 music_sheet.inc 的老调用方式，输出 "cls score cx cy w h"） */
    int compat = (argc >= 6 && !self);
    const char *model = self ? NULL : (argc > 1 ? argv[1] : NULL);
    const char *ppm = self ? (argc > 2 ? argv[2] : NULL) : (argc > 2 ? argv[2] : NULL);
    const char *outp = (!self && argc > 3) ? argv[3] : NULL;
    float conf = (!self && argc > 4) ? (float)atof(argv[4]) : 0.25f;

    if (!ppm) {
        fprintf(stderr, "用法: %s model.rknn in.ppm out.txt [conf]\n       %s --selftest in.ppm\n",
                argv[0], argv[0]);
        return 1;
    }

    /* 兼容模式下 stdout 只能有框：先把诊断信息全部导到 stderr */
    int saved_out = -1;
    if (compat) { fflush(stdout); saved_out = dup(1); dup2(2, 1); }

    int W = 0, H = 0;
    unsigned char *img = NULL;
    if (compat) {
        W = atoi(argv[3]); H = atoi(argv[4]);
        conf = (float)atof(argv[5]);
        outp = NULL;
        img = load_raw(ppm, W, H);
    } else {
        img = load_ppm(ppm, &W, &H);
    }
    if (!img) return 1;
    printf("图像 %dx%d\n", W, H);

    staff_t st[32];
    int ns = find_staves(img, W, H, st, 32);
    printf("谱表 %d 组\n", ns);
    for (int i = 0; i < ns; i++)
        printf("  staff[%d] y=%d..%d sp=%d\n", i, st[i].top, st[i].bot, st[i].sp);

    /* 分块计划 */
    typedef struct { int x, y, w, h; } tile_t;
    tile_t *tiles = calloc(4096, sizeof(tile_t));
    int nt = 0;
    for (int i = 0; i < ns; i++) {
        int sp = st[i].sp;
        int y0 = st[i].top - sp * 5 / 2;
        int y1 = st[i].bot + sp * 5 / 2;
        if (y0 < 0) y0 = 0;
        if (y1 > H) y1 = H;
        int sh = y1 - y0;
        int tw = (int)((float)sp * 640.0f / 12.0f + 0.5f);
        int minw = (int)(sh * 1.1f);
        if (tw < minw) tw = minw;
        if (tw > W) tw = W;
        int step = tw * 85 / 100;
        if (step < 1) step = 1;
        for (int x = 0; x + 24 < W && nt < 4096; x += step) {
            int w2 = (x + tw > W) ? W - x : tw;
            tiles[nt].x = x; tiles[nt].y = y0; tiles[nt].w = w2; tiles[nt].h = sh;
            nt++;
        }
    }
    printf("分块 %d 个\n", nt);
    for (int i = 0; i < nt; i++)
        printf("  tile[%d] %d,%d %dx%d\n", i, tiles[i].x, tiles[i].y, tiles[i].w, tiles[i].h);

    if (self) { free(tiles); free(img); return 0; }

    if (rknn_open(model) != 0) return 1;

    unsigned char *canvas = malloc((size_t)IMG * IMG * 3);
    box_t *all = calloc(MAX_BOX, sizeof(box_t));
    box_t *tmp = calloc(MAX_BOX, sizeof(box_t));
    int na = 0, n = 0;
    double t_all0 = now_ms();

    /* 1) 整页 640 */
    double lb0 = now_ms();
    float sc = letterbox(img, W, H, 0, 0, W, H, canvas);
    g_lb_ms += now_ms() - lb0;
    n = rknn_forward(canvas, tmp, MAX_BOX, conf);
    if (n > 0) map_back(tmp, n, sc, 0, 0, all, &na);
    printf("整页640: %d 框\n", n);

    /* 2) 裁行分块 640 */
    int n_tile_boxes = 0;
    for (int i = 0; i < nt; i++) {
        lb0 = now_ms();
        sc = letterbox(img, W, H, tiles[i].x, tiles[i].y, tiles[i].w, tiles[i].h, canvas);
        g_lb_ms += now_ms() - lb0;
        n = rknn_forward(canvas, tmp, MAX_BOX, conf);
        if (n > 0) { n_tile_boxes += n; map_back(tmp, n, sc, tiles[i].x, tiles[i].y, all, &na); }
    }
    printf("分块640: %d 框\n", n_tile_boxes);

    /* 3) 整页 1024 只捞谱号/休止/升降 —— 模型输入固定 640，这里用 2x 放大跑两遍不划算，
     *    改成：把整页按 640 的 1.6 倍放大后分 4 块各跑一次 640。简化起见先不做，
     *    低音谱号靠"钢琴第二行=低音"规则补。 */

    float nthr = getenv("NMS") ? (float)atof(getenv("NMS")) : 0.5f;
    int keep = nms(all, na, nthr);
    printf("NMS iou=%.2f\n", nthr);
    printf("合并(去重后): %d 框, NPU %d 次 %.1f ms (平均 %.1f ms)\n",
           keep, g_npu_calls, g_npu_ms, g_npu_calls ? g_npu_ms / g_npu_calls : 0);
    printf("总耗时 %.0f ms（其中 letterbox %.0f ms，NPU %.0f ms）\n",
           now_ms() - t_all0, g_lb_ms, g_npu_ms);

    int cnt[NCLS] = {0};
    for (int i = 0; i < keep; i++) cnt[all[i].cls]++;
    for (int c = 0; c < NCLS; c++)
        if (cnt[c]) printf("  %-12s %d\n", NAMES[c], cnt[c]);

    if (compat) {
        fflush(stdout);
        if (saved_out >= 0) { dup2(saved_out, 1); close(saved_out); saved_out = -1; }
        static const int MAP[NCLS] = {0, 1, 2, 3, 4, 5, -1, -1, -1, -1};  /* 5=低音谱号 */
        for (int i = 0; i < keep; i++) {
            int oc = MAP[all[i].cls];
            if (oc < 0) continue;
            printf("%d %.4f %.1f %.1f %.1f %.1f\n", oc, all[i].score,
                   (all[i].x1 + all[i].x2) * 0.5f, (all[i].y1 + all[i].y2) * 0.5f,
                   all[i].x2 - all[i].x1, all[i].y2 - all[i].y1);
        }
        fflush(stdout);
    }
    if (outp) {
        FILE *f = fopen(outp, "w");
        if (f) {
            for (int i = 0; i < keep; i++)
                fprintf(f, "%d %.4f %.1f %.1f %.1f %.1f\n", all[i].cls, all[i].score,
                        all[i].x1, all[i].y1, all[i].x2, all[i].y2);
            fclose(f);
            printf("框写到 %s\n", outp);
        }
    }
    rknn_destroy(g_ctx);
    free(canvas); free(all); free(tmp); free(tiles); free(img);
    return 0;
}
