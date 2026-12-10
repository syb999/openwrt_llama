/* asr_sherpa — sherpa-onnx sense-voice 离线识别（aarch64 glibc）
 *
 * 用法:
 *   asr_sherpa <model_dir> <audio.wav>            输出一行纯文本
 *   asr_sherpa <model_dir> <a.wav> <b.wav> ...    每行 "文件名<TAB>文本"
 *
 * model_dir 里要有 tokens.txt 和 model.int8.onnx。
 * 音频必须是 16k / 单声道 / 16-bit PCM WAV（voice 插件会先用 ffmpeg 转好）。
 * 用 /opt/glibc 的 loader 跑：
 *   LD_LIBRARY_PATH=/opt/glibc:/opt/asr/lib \
 *   /opt/glibc/ld-linux-aarch64.so.1 /opt/asr/asr_sherpa ...
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <dlfcn.h>
#include "c-api.h"

/* 板上那份 libsherpa-onnx-c-api.so 被 strip 掉了 section header，
 * 链接器读不到 dynsym；改用 dlopen + dlsym，运行时按名字取。 */
static const SherpaOnnxOfflineRecognizer *(*p_create)(const SherpaOnnxOfflineRecognizerConfig *);
static void (*p_destroy_rec)(const SherpaOnnxOfflineRecognizer *);
static const SherpaOnnxOfflineStream *(*p_create_stream)(const SherpaOnnxOfflineRecognizer *);
static void (*p_destroy_stream)(const SherpaOnnxOfflineStream *);
static void (*p_accept)(const SherpaOnnxOfflineStream *, int32_t, const float *, int32_t);
static void (*p_decode)(const SherpaOnnxOfflineRecognizer *, const SherpaOnnxOfflineStream *);
static const SherpaOnnxOfflineRecognizerResult *(*p_result)(const SherpaOnnxOfflineStream *);
static void (*p_destroy_result)(const SherpaOnnxOfflineRecognizerResult *);

static int load_api(void) {
    const char *names[] = {"libsherpa-onnx-c-api.so",
                           "/opt/asr/lib/libsherpa-onnx-c-api.so",
                           "/opt/tts-rk3566/lib/libsherpa-onnx-c-api.so", NULL};
    void *h = NULL;
    for (int i = 0; names[i] && !h; i++) h = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
    if (!h) { fprintf(stderr, "dlopen 失败: %s\n", dlerror()); return 0; }
    p_create = dlsym(h, "SherpaOnnxCreateOfflineRecognizer");
    p_destroy_rec = dlsym(h, "SherpaOnnxDestroyOfflineRecognizer");
    p_create_stream = dlsym(h, "SherpaOnnxCreateOfflineStream");
    p_destroy_stream = dlsym(h, "SherpaOnnxDestroyOfflineStream");
    p_accept = dlsym(h, "SherpaOnnxAcceptWaveformOffline");
    p_decode = dlsym(h, "SherpaOnnxDecodeOfflineStream");
    p_result = dlsym(h, "SherpaOnnxGetOfflineStreamResult");
    p_destroy_result = dlsym(h, "SherpaOnnxDestroyOfflineRecognizerResult");
    if (!p_create || !p_destroy_rec || !p_create_stream || !p_destroy_stream ||
        !p_accept || !p_decode || !p_result || !p_destroy_result) {
        fprintf(stderr, "sherpa-onnx 缺少离线识别符号（版本太老？）\n");
        return 0;
    }
    return 1;
}

static int16_t *read_wav16(const char *path, long *nsamp) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    unsigned char hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
        fclose(f); return NULL;
    }
    int rate = 0, ch = 0, bits = 0, fmt = 0;
    int16_t *out = NULL;
    long n = 0;
    for (;;) {
        unsigned char ck[8];
        if (fread(ck, 1, 8, f) != 8) break;
        uint32_t sz = (uint32_t)ck[4] | ((uint32_t)ck[5] << 8) |
                      ((uint32_t)ck[6] << 16) | ((uint32_t)ck[7] << 24);
        if (!memcmp(ck, "fmt ", 4)) {
            unsigned char b[40];
            uint32_t r = sz < sizeof(b) ? sz : (uint32_t)sizeof(b);
            if (fread(b, 1, r, f) != r) break;
            fmt = b[0] | (b[1] << 8);
            ch = b[2] | (b[3] << 8);
            rate = b[4] | (b[5] << 8) | (b[6] << 16) | (b[7] << 24);
            bits = b[14] | (b[15] << 8);
            if (sz > r) fseek(f, (long)(sz - r), SEEK_CUR);
        } else if (!memcmp(ck, "data", 4)) {
            if (fmt != 1 || ch != 1 || rate != 16000 || bits != 16) {
                fprintf(stderr, "需要 16k/单声道/16bit PCM（实际 %d Hz, %d ch, %d bit）\n",
                        rate, ch, bits);
                break;
            }
            n = (long)(sz / 2);
            out = malloc((size_t)n * sizeof(int16_t));
            if (!out) break;
            if (fread(out, 2, (size_t)n, f) != (size_t)n) { free(out); out = NULL; }
            break;
        } else {
            fseek(f, (long)sz + (long)(sz & 1), SEEK_CUR);
        }
    }
    fclose(f);
    *nsamp = out ? n : 0;
    return out;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "用法: %s <model_dir> <a.wav> [b.wav ...]\n", argv[0]);
        return 2;
    }
    char tokens[512], model[512];
    snprintf(tokens, sizeof(tokens), "%s/tokens.txt", argv[1]);
    snprintf(model, sizeof(model), "%s/model.int8.onnx", argv[1]);
    if (access(tokens, R_OK) || access(model, R_OK)) {
        fprintf(stderr, "缺模型文件: %s 或 %s\n", tokens, model);
        return 3;
    }

    SherpaOnnxOfflineRecognizerConfig c;
    memset(&c, 0, sizeof(c));
    c.feat_config.sample_rate = 16000;
    c.feat_config.feature_dim = 80;
    c.model_config.tokens = tokens;
    c.model_config.num_threads = 4;
    c.model_config.debug = 0;
    c.model_config.provider = "cpu";
    c.model_config.sense_voice.model = model;
    c.model_config.sense_voice.language = "";
    c.model_config.sense_voice.use_itn = 1;
    c.decoding_method = "greedy_search";
    c.max_active_paths = 4;

    if (!load_api()) return 4;
    if (getenv("ASR_DEBUG")) fprintf(stderr, "api loaded\n");
    const SherpaOnnxOfflineRecognizer *rec = p_create(&c);
    if (getenv("ASR_DEBUG")) fprintf(stderr, "recognizer=%p\n", (void*)rec);
    if (!rec) { fprintf(stderr, "识别器创建失败\n"); return 4; }

    int multi = argc > 3 || getenv("ASR_TABBED") != NULL;
    for (int i = 2; i < argc; i++) {
        long n = 0;
        int16_t *pcm = read_wav16(argv[i], &n);
        if (!pcm || n <= 0) {
            fprintf(stderr, "跳过 %s（读不出 PCM）\n", argv[i]);
            free(pcm);
            continue;
        }
        float *fbuf = malloc((size_t)n * sizeof(float));
        if (!fbuf) { free(pcm); break; }
        for (long k = 0; k < n; k++) fbuf[k] = (float)pcm[k] / 32768.0f;
        const SherpaOnnxOfflineStream *st = p_create_stream(rec);
        p_accept(st, 16000, fbuf, (int32_t)n);
        p_decode(rec, st);
        const SherpaOnnxOfflineRecognizerResult *r = p_result(st);
        const char *txt = (r && r->text) ? r->text : "";
        if (multi) {
            const char *b = strrchr(argv[i], '/');
            printf("%s\t%s\n", b ? b + 1 : argv[i], txt);
        } else {
            printf("%s\n", txt);
        }
        fflush(stdout);
        p_destroy_result(r);
        p_destroy_stream(st);
        free(fbuf);
        free(pcm);
    }
    p_destroy_rec(rec);
    return 0;
}
