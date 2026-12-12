/* Device selftest for app/native/host/vorbis_native.c (contract: vorbis_native.h).
 * Usage: vorbis-native-selftest <vector dir>. Each vector <name> has
 * <name>.ogg (libvorbis encode), <name>.f32 (libvorbis float decode,
 * interleaved) and <name>.txt ("rate channels frames"), written by
 * tools/make_vorbis_vectors.py. Prints "vorbis_native selftest: OK" and exits 0
 * when every check passes. */
#include "vorbis_native.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    char name[32];
    int rate, channels;
    int64_t frames;
    float *ref;
    uint8_t *ogg;
    size_t ogg_size;
} vector;

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); ++failures; } } while (0)

static uint8_t *load_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FAIL: cannot open %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = malloc((size_t)n + 1);
    if (!data || fread(data, 1, (size_t)n, f) != (size_t)n) { printf("FAIL: cannot read %s\n", path); exit(2); }
    fclose(f);
    data[n] = 0;
    *size = (size_t)n;
    return data;
}

static void load_vector(const char *dir, const char *name, vector *v)
{
    char path[512];
    size_t size;
    memset(v, 0, sizeof *v);
    snprintf(v->name, sizeof v->name, "%s", name);
    snprintf(path, sizeof path, "%s/%s.txt", dir, name);
    char *text = (char *)load_file(path, &size);
    long long frames = 0;
    if (sscanf(text, "%d %d %lld", &v->rate, &v->channels, &frames) != 3) { printf("FAIL: bad %s\n", path); exit(2); }
    free(text);
    v->frames = frames;
    snprintf(path, sizeof path, "%s/%s.f32", dir, name);
    v->ref = (float *)load_file(path, &size);
    if (size != (size_t)frames * (size_t)v->channels * sizeof(float)) { printf("FAIL: %s size %zu\n", path, size); exit(2); }
    snprintf(path, sizeof path, "%s/%s.ogg", dir, name);
    v->ogg = load_file(path, &v->ogg_size);
}

static vn_file *open_copy(const vector *v, size_t size)
{
    uint8_t *copy = malloc(size);
    memcpy(copy, v->ogg, size);
    int error = 0;
    vn_file *f = vn_open(copy, size, &error);
    if (!f) CHECK(error < 0, "%s: failed open reports error %d", v->name, error);
    return f;
}

/* SNR (dB) and peak error of decoded PCM against the reference from `frame`. */
static void compare(const vector *v, const int16_t *pcm, int64_t frame, int64_t count, double *snr, double *peak)
{
    double signal = 0.0, noise = 0.0, worst = 0.0;
    const float *ref = v->ref + frame * v->channels;
    for (int64_t i = 0; i < count * v->channels; ++i) {
        double r = ref[i], d = pcm[i] / 32768.0 - r;
        signal += r * r;
        noise += d * d;
        if (fabs(d) > worst) worst = fabs(d);
    }
    *snr = noise > 0.0 ? 10.0 * log10((signal + 1e-30) / noise) : 200.0;
    *peak = worst;
}

/* Read `frames` frames (or to the end) with varying request sizes. */
static int64_t read_frames(vn_file *f, const vector *v, int16_t *dst, int64_t frames, int *errors)
{
    static const int sizes[] = { 4096, 4094, 4, 37 * 4 + 1, 65536, 6, 8192, 2050 };
    int block = 2 * v->channels;
    int64_t got = 0;
    for (unsigned k = 0; got < frames; ++k) {
        int want = sizes[k % (sizeof sizes / sizeof *sizes)];
        if ((int64_t)want / block > frames - got) want = (int)(frames - got) * block;
        int n = vn_read(f, dst + got * v->channels, want);
        if (n < 0 || n > want || n % block) {
            if (++*errors <= 3) printf("FAIL: %s: vn_read(%d) returned %d\n", v->name, want, n);
            ++failures;
            break;
        }
        if (n == 0) break;
        got += n / block;
    }
    return got;
}

static void test_full(const vector *v)
{
    vn_file *f = open_copy(v, v->ogg_size);
    CHECK(f, "%s: open failed", v->name);
    if (!f) return;
    CHECK(vn_channels(f) == v->channels, "%s: channels %d, want %d", v->name, vn_channels(f), v->channels);
    CHECK(vn_rate(f) == v->rate, "%s: rate %d, want %d", v->name, vn_rate(f), v->rate);
    CHECK(vn_pcm_total(f) == v->frames, "%s: pcm_total %lld, want %lld", v->name, (long long)vn_pcm_total(f), (long long)v->frames);
    CHECK(vn_time_tell(f) == 0.0, "%s: tell at open %f", v->name, vn_time_tell(f));
    int16_t *pcm = calloc((size_t)(v->frames + 70000) * v->channels, sizeof *pcm);
    int errors = 0;
    int64_t got = read_frames(f, v, pcm, v->frames + 65536, &errors);
    CHECK(got == v->frames, "%s: decoded %lld frames, want %lld", v->name, (long long)got, (long long)v->frames);
    CHECK(vn_read(f, pcm, 4096) == 0 && vn_read(f, pcm, 4096) == 0, "%s: read past the end is not 0", v->name);
    double tell = vn_time_tell(f), want = (double)v->frames / v->rate;
    CHECK(fabs(tell - want) < 1e-9, "%s: tell at end %.9f, want %.9f", v->name, tell, want);
    double snr, peak;
    compare(v, pcm, 0, got < v->frames ? got : v->frames, &snr, &peak);
    printf("%s: %lld frames, SNR %.1f dB, peak error %.6f\n", v->name, (long long)got, snr, peak);
    CHECK(snr >= 70.0 && peak <= 0.002, "%s: decode differs from libvorbis (SNR %.1f dB, peak %.6f)", v->name, snr, peak);

    /* Rewind after the end, as the game loops BGM. */
    CHECK(vn_time_seek(f, 0.0) == 0, "%s: rewind failed", v->name);
    int64_t n = read_frames(f, v, pcm, 4096, &errors);
    compare(v, pcm, 0, n, &snr, &peak);
    CHECK(n == 4096 && snr >= 70.0, "%s: after rewind %lld frames, SNR %.1f dB", v->name, (long long)n, snr);
    free(pcm);
    vn_close(f);
}

static void test_seek(const vector *v)
{
    vn_file *f = open_copy(v, v->ogg_size);
    CHECK(f, "%s: open failed", v->name);
    if (!f) return;
    double length = (double)v->frames / v->rate;
    double times[] = { 1.2345, 0.0, 0.5, length - 0.05, 2.0 / 3.0, length * 0.5, 1e-9, length - 1.0 / v->rate };
    int16_t *pcm = malloc(4096 * 2 * sizeof *pcm);
    int errors = 0;
    double worst_snr = 200.0, worst_peak = 0.0;
    for (unsigned k = 0; k < sizeof times / sizeof *times; ++k) {
        double t = times[k];
        int64_t target = (int64_t)(t * v->rate);
        CHECK(vn_time_seek(f, t) == 0, "%s: seek %.9f failed", v->name, t);
        double tell = vn_time_tell(f);
        CHECK(fabs(tell - (double)target / v->rate) < 1e-9, "%s: tell after seek %.9f is %.9f, want %.9f", v->name, t, tell,
              (double)target / v->rate);
        int64_t expect = v->frames - target < 4096 ? v->frames - target : 4096;
        int64_t n = read_frames(f, v, pcm, 4096, &errors);
        CHECK(n == expect, "%s: after seek %.9f read %lld frames, want %lld", v->name, t, (long long)n, (long long)expect);
        double snr, peak;
        compare(v, pcm, target, n < expect ? n : expect, &snr, &peak);
        if (snr < worst_snr) worst_snr = snr;
        if (peak > worst_peak) worst_peak = peak;
        CHECK(snr >= 60.0 && peak <= 0.004, "%s: after seek %.9f (frame %lld) SNR %.1f dB, peak %.6f", v->name, t,
              (long long)target, snr, peak);
        double after = vn_time_tell(f), want = (double)(target + n) / v->rate;
        CHECK(fabs(after - want) < 1e-9, "%s: tell after seek %.9f + %lld frames is %.9f, want %.9f", v->name, t, (long long)n,
              after, want);
    }
    printf("%s: seeks worst SNR %.1f dB, peak error %.6f\n", v->name, worst_snr, worst_peak);

    /* Invalid seeks keep the position. */
    CHECK(vn_time_seek(f, 1.0) == 0, "%s: seek 1.0 failed", v->name);
    int64_t n = read_frames(f, v, pcm, 1000, &errors);
    int64_t at = (int64_t)(1.0 * v->rate) + n;
    double before = vn_time_tell(f);
    double bad[] = { -0.001, -5.0, length, length + 3.0 };
    for (unsigned k = 0; k < sizeof bad / sizeof *bad; ++k) {
        int r = vn_time_seek(f, bad[k]);
        CHECK(r == VN_EINVAL, "%s: seek %.6f returned %d, want %d", v->name, bad[k], r, VN_EINVAL);
        CHECK(vn_time_tell(f) == before, "%s: seek %.6f moved tell to %.9f", v->name, bad[k], vn_time_tell(f));
    }
    n = read_frames(f, v, pcm, 2048, &errors);
    double snr, peak;
    compare(v, pcm, at, n, &snr, &peak);
    CHECK(n == 2048 && snr >= 60.0, "%s: read after invalid seeks: %lld frames, SNR %.1f dB", v->name, (long long)n, snr);
    free(pcm);
    vn_close(f);
}

static void test_bad(const vector *v)
{
    uint8_t *junk = malloc(8192);
    for (int i = 0; i < 8192; ++i) junk[i] = (uint8_t)(i * 7919u >> 3);
    int error = 0;
    vn_file *f = vn_open(junk, 8192, &error);
    CHECK(!f && error < 0, "junk data opened (error %d)", error);
    if (f) vn_close(f);
    f = vn_open(NULL, 0, NULL);
    CHECK(!f, "empty data opened");
    if (f) vn_close(f);
    /* A truncated file must not crash or loop: open may fail; reads must end. */
    size_t cut[] = { 58, 4000, v->ogg_size / 3, v->ogg_size - 1 };
    int16_t *pcm = malloc(4096 * 2 * sizeof *pcm);
    for (unsigned k = 0; k < sizeof cut / sizeof *cut; ++k) {
        f = open_copy(v, cut[k]);
        if (!f) continue;
        long reads = 0;
        while (vn_read(f, pcm, 8192) > 0 && ++reads < 100000) {}
        CHECK(reads < 100000, "%s cut at %zu bytes: reads never end", v->name, cut[k]);
        vn_close(f);
    }
    free(pcm);
}

typedef struct { const vector *v; double snr; int64_t frames; } job;

static void *decode_job(void *arg)
{
    job *j = arg;
    uint8_t *copy = malloc(j->v->ogg_size);
    memcpy(copy, j->v->ogg, j->v->ogg_size);
    vn_file *f = vn_open(copy, j->v->ogg_size, NULL);
    if (!f) return NULL;
    int16_t *pcm = calloc((size_t)(j->v->frames + 70000) * j->v->channels, sizeof *pcm);
    int errors = 0;
    j->frames = read_frames(f, j->v, pcm, j->v->frames, &errors);
    double peak;
    compare(j->v, pcm, 0, j->frames, &j->snr, &peak);
    free(pcm);
    vn_close(f);
    return NULL;
}

static void test_threads(const vector *a, const vector *b)
{
    job jobs[4] = { { a, 0, 0 }, { b, 0, 0 }, { a, 0, 0 }, { b, 0, 0 } };
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i) pthread_create(&threads[i], NULL, decode_job, &jobs[i]);
    for (int i = 0; i < 4; ++i) pthread_join(threads[i], NULL);
    for (int i = 0; i < 4; ++i)
        CHECK(jobs[i].frames == jobs[i].v->frames && jobs[i].snr >= 70.0, "thread %d (%s): %lld frames, SNR %.1f dB", i,
              jobs[i].v->name, (long long)jobs[i].frames, jobs[i].snr);
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void test_speed(const vector *v)
{
    int16_t *pcm = malloc(4096 * 2 * sizeof *pcm);
    double best = 1e9;
    for (int round = 0; round < 3; ++round) {
        vn_file *f = open_copy(v, v->ogg_size);
        if (!f) break;
        double start = now_s();
        int n;
        while ((n = vn_read(f, pcm, 0x8000 / 8)) > 0) {}
        double spent = now_s() - start;
        vn_close(f);
        if (spent < best) best = spent;
    }
    double audio = (double)v->frames / v->rate;
    printf("%s: decode %.2f ms per second of audio (%.2f%% of real time)\n", v->name, best * 1000.0 / audio, 100.0 * best / audio);
    CHECK(best / audio < 0.04, "%s: decode is %.2f%% of real time, budget 4%%", v->name, 100.0 * best / audio);
    free(pcm);
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: %s <vector dir>\n", argv[0]); return 2; }
    vector st44, mono22;
    load_vector(argv[1], "st44", &st44);
    load_vector(argv[1], "mono22", &mono22);
    const vector *all[] = { &st44, &mono22 };
    for (int i = 0; i < 2; ++i) {
        test_full(all[i]);
        test_seek(all[i]);
    }
    test_bad(&st44);
    test_threads(&st44, &mono22);
    test_speed(&st44);
    if (failures) {
        printf("vorbis_native selftest: %d FAILED\n", failures);
        return 1;
    }
    printf("vorbis_native selftest: OK\n");
    return 0;
}
