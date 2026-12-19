#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

typedef int (*fn_query_exp_t)(int ch, void *pInfo);
typedef int (*fn_load_bin_t)(int ch, const char *path, uint32_t user_key);
typedef int (*fn_get_c2g_t)(int ch, void *pC2G);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_syms_resolved = 0;
static fn_query_exp_t g_real_query = NULL;
static fn_load_bin_t g_fn_load = NULL;
static fn_get_c2g_t g_fn_getc2g = NULL;

static int g_call_count = 0;
static int g_last_mode = -1;
static int g_last_lrc = 0;
static int g_retry_done = 0;
static uint64_t g_last_load_ms = 0;

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    /* Approximate ms (~1024 units/sec) without emitting libgcc __aeabi_uldivmod. */
    return ((uint64_t)(uint32_t)ts.tv_sec << 10) + ((uint32_t)ts.tv_nsec >> 20);
}

static void resolve_symbols_locked(void) {
    if (g_syms_resolved) {
        return;
    }
    g_real_query = (fn_query_exp_t)dlsym(RTLD_NEXT, "MI_ISP_QueryExposureInfo");
    g_fn_load = (fn_load_bin_t)dlsym(RTLD_NEXT, "MI_ISP_Load_ISPCmdBinFile");
    g_fn_getc2g = (fn_get_c2g_t)dlsym(RTLD_NEXT, "MI_ISP_GetColorToGray");
    g_syms_resolved = 1;
}

static int read_gpio36_night(int *out_mode) {
    FILE *f = fopen("/sys/class/gpio/gpio36/value", "r");
    if (!f) {
        return -1;
    }
    char buf[8] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) {
        return -1;
    }
    *out_mode = (buf[0] == '1') ? 1 : 0;
    return 0;
}

static int detect_night_mode(int ch) {
    int mode = 0;
    if (read_gpio36_night(&mode) == 0) {
        return mode;
    }
    if (g_fn_getc2g) {
        uint32_t c2g_buf[24];
        memset(c2g_buf, 0, sizeof(c2g_buf));
        if (g_fn_getc2g(ch, c2g_buf) == 0) {
            return (c2g_buf[0] != 0) ? 1 : 0;
        }
    }
    return 0;
}

/* Hook MI_ISP_QueryExposureInfo (2 pointer/int args) to inject factory CMCC-V2 day/night ISP IQ bin. */
int MI_ISP_QueryExposureInfo(int ch, void *pInfo) {
    pthread_mutex_lock(&g_lock);
    resolve_symbols_locked();
    fn_query_exp_t real_query = g_real_query;
    pthread_mutex_unlock(&g_lock);

    if (!real_query) {
        return -1;
    }

    int rc = real_query(ch, pInfo);
    if (rc != 0) {
        return rc;
    }

    pthread_mutex_lock(&g_lock);
    if (g_call_count < 2) {
        g_call_count++;
    }
    if (g_call_count < 2) {
        pthread_mutex_unlock(&g_lock);
        return rc;
    }

    if (access("/tmp/cmcc_iq_reload", F_OK) == 0) {
        unlink("/tmp/cmcc_iq_reload");
        g_last_mode = -1;
        g_retry_done = 0;
        g_last_load_ms = 0;
    }

    int cur_mode = detect_night_mode(ch);
    uint64_t now_ms = monotonic_ms();

    int need_load = 0;
    if (g_last_mode == -1) {
        need_load = 1;
    } else if (cur_mode != g_last_mode && (now_ms == 0 || now_ms - g_last_load_ms >= 3000ULL)) {
        need_load = 1;
        g_retry_done = 0;
    } else if (g_last_lrc != 0 && !g_retry_done && (now_ms != 0 && now_ms - g_last_load_ms >= 5000ULL)) {
        need_load = 1;
        g_retry_done = 1;
    }

    if (need_load && g_fn_load) {
        const char *path = (cur_mode == 1)
            ? "/etc/sensors/iqfile/night.bin"
            : "/etc/sensors/iqfile/day.bin";
        if (access(path, R_OK) == 0) {
            int lrc = g_fn_load(ch, path, 1234U);
            syslog(LOG_INFO, "cmcc_iq: MI_ISP_Load_ISPCmdBinFile(ch=%d, %s, 1234) -> %d", ch, path, lrc);
            g_last_mode = cur_mode;
            g_last_lrc = lrc;
            g_last_load_ms = now_ms;
        }
    }

    pthread_mutex_unlock(&g_lock);
    return rc;
}
