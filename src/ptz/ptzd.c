/*
 * ptzd.c - Pure userspace PTZ stepper & HTTP/UDP-beacon daemon for CMCC-V2 (MSC313E)
 *
 * Hardware contract (SigmaStar MSC313E RIU @ 0x1f200000, size 0x8000):
 *   - Padmux bank 0x101e + GPIO bank 0x103c (mux GPIO18 + 4-phase ULN2003/stepper coils)
 *   - Pan (X) max 3750 half-steps, Tilt (Y) max 630 half-steps
 *   - Coils are always de-energized after moves, on /stop, and on SIGTERM/SIGINT/atexit
 *
 * HTTP API on 0.0.0.0:8085 + 5s UDP beacon to <default_gateway>:18554
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* Verified physical motor polarity (1 or -1); calibrated empirically via snapshots */
#define PAN_SIGN   1
#define TILT_SIGN -1

#define RIU_PHYS_BASE    0x1f200000UL
#define RIU_MAP_SIZE     0x8000UL

/* Bank 0x103c GPIO registers (byte offsets from 0x1f200000) */
#define REG_MUX          0x7858  /* GPIO 18: 1 = Pan/X, 0 = Tilt/Y */
#define REG_D            0x79c0
#define REG_C            0x79c4
#define REG_B            0x79c8
#define REG_A            0x79cc

#define MAX_X            3750
#define MAX_Y            630
#define MAX_SINGLE_DX    3800
#define MAX_SINGLE_DY    700
#define DEFAULT_SPEED    500

#define HTTP_PORT        8085
#define BEACON_PORT      18554
#define BEACON_INTERVAL  5

#define PRESETS_PATH     "/etc/ptz_presets.json"
#define PRESETS_TMP_PATH "/etc/ptz_presets.json.tmp"
#define POS_CACHE_PATH   "/tmp/ptz_pos"
#define GPIO_NIGHT_PATH  "/sys/class/gpio/gpio36/value"
#define MAC_SYSFS_PATH   "/sys/class/net/wlan0/address"
#define DEFAULT_MAC      "00:00:00:00:00:00"
#define DEFAULT_IP       "0.0.0.0"

#define MAX_PRESETS      32

typedef struct {
    char name[36];
    int x;
    int y;
    bool used;
} preset_t;

typedef enum {
    CMD_NONE = 0,
    CMD_MOVE,
    CMD_GOTO,
    CMD_HOME
} motor_cmd_type_t;

typedef struct {
    motor_cmd_type_t type;
    int dx;
    int dy;
    int target_x;
    int target_y;
    int speed;
    bool calibrate;
    uint64_t seq;
} motor_cmd_t;

/* 8-step half-step sequence (A, B, C, D) */
static const uint8_t HALF_STEP_SEQ[8][4] = {
    {1, 0, 0, 0},
    {1, 1, 0, 0},
    {0, 1, 0, 0},
    {0, 1, 1, 0},
    {0, 0, 1, 0},
    {0, 0, 1, 1},
    {0, 0, 0, 1},
    {1, 0, 0, 1}
};

static int g_mem_fd = -1;
static volatile uint8_t *g_riu = NULL;

static pthread_mutex_t g_state_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cmd_cond  = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_done_cond = PTHREAD_COND_INITIALIZER;

static atomic_int g_stop_flag = 0;
static atomic_int g_running   = 1;

static int  g_cur_x = MAX_X / 2;
static int  g_cur_y = MAX_Y / 2;
static int  g_speed = DEFAULT_SPEED;
static bool g_calibrated = false;
static bool g_moving = false;
static uint8_t g_pan_phase = 0;
static uint8_t g_tilt_phase = 0;
static char g_night_mode[16] = "auto";

static uint64_t g_next_seq = 1;
static uint64_t g_done_seq = 0;
static bool g_has_pending = false;
static motor_cmd_t g_pending_cmd;

static preset_t g_presets[MAX_PRESETS];

/* ---------- Low-level RIU /dev/mem motor hardware ---------- */

static inline void pin_set(uint32_t off, int val) {
    if (!g_riu) return;
    volatile uint8_t *reg = g_riu + off;
    if (val) {
        *reg |= 0x10;
    } else {
        *reg &= 0xef;
    }
}

static void coils_off(void) {
    if (!g_riu) return;
    pin_set(REG_A, 0);
    pin_set(REG_B, 0);
    pin_set(REG_C, 0);
    pin_set(REG_D, 0);
    pin_set(REG_MUX, 0);
}

static void cleanup_hw(void) {
    coils_off();
    if (g_riu && g_riu != MAP_FAILED) {
        munmap((void *)g_riu, RIU_MAP_SIZE);
        g_riu = NULL;
    }
    if (g_mem_fd >= 0) {
        close(g_mem_fd);
        g_mem_fd = -1;
    }
}

static int init_hw(void) {
    g_mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (g_mem_fd < 0) {
        perror("open /dev/mem");
        return -1;
    }
    void *m = mmap(NULL, RIU_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_mem_fd, RIU_PHYS_BASE);
    if (m == MAP_FAILED) {
        perror("mmap /dev/mem");
        close(g_mem_fd);
        g_mem_fd = -1;
        return -1;
    }
    g_riu = (volatile uint8_t *)m;

    /* Init Padmux (bank 0x101e) */
    *(volatile uint8_t *)(g_riu + 0x3c1d) = 0x00;
    *(volatile uint8_t *)(g_riu + 0x3c48) &= 0xcc;
    *(volatile uint8_t *)(g_riu + 0x3c3c) &= 0x3c;
    *(volatile uint8_t *)(g_riu + 0x3d41) &= 0x7f;
    *(volatile uint8_t *)(g_riu + 0x3c30) &= 0xfc;
    *(volatile uint8_t *)(g_riu + 0x3c0d) &= 0xfc;
    *(volatile uint8_t *)(g_riu + 0x3c0c) &= 0xf8;
    *(volatile uint8_t *)(g_riu + 0x3c11) &= 0xf8;

    /* Clear OEN bit 5 (&= 0xdf) on all 5 motor GPIO registers, then clear OUT bit 4 */
    static const uint32_t regs[5] = { REG_MUX, REG_D, REG_C, REG_B, REG_A };
    for (int i = 0; i < 5; i++) {
        *(volatile uint8_t *)(g_riu + regs[i]) &= 0xdf;
        *(volatile uint8_t *)(g_riu + regs[i]) &= 0xef;
    }
    coils_off();
    return 0;
}

static void sleep_us(int us) {
    if (us <= 0) return;
    struct timespec ts;
    ts.tv_sec = us / 1000000;
    ts.tv_nsec = (long)(us % 1000000) * 1000L;
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &ts) == EINTR) {
        if (atomic_load(&g_stop_flag) || !atomic_load(&g_running)) break;
    }
}

static int calc_step_delay_us(int speed, int step_idx) {
    if (speed < 100) speed = 100;
    if (speed > 1200) speed = 1200;

    int base_us;
    if (speed <= 500) {
        base_us = 2000 + (500 - speed) * 4;
    } else {
        base_us = 2000 - ((speed - 500) * 650) / 300;
        if (base_us < 1100) base_us = 1100;
    }

    if (step_idx < 30 && base_us < 4000) {
        return 4000 - ((4000 - base_us) * step_idx) / 30;
    }
    return base_us;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* ---------- Transient position & persistent preset storage ---------- */

static void save_pos_cache(int x, int y, bool calibrated) {
    FILE *f = fopen(POS_CACHE_PATH ".tmp", "w");
    if (!f) return;
    fprintf(f, "%d %d %d\n", x, y, calibrated ? 1 : 0);
    fclose(f);
    rename(POS_CACHE_PATH ".tmp", POS_CACHE_PATH);
}

static void load_pos_cache(void) {
    FILE *f = fopen(POS_CACHE_PATH, "r");
    if (!f) return;
    int x = MAX_X / 2, y = MAX_Y / 2, cal = 0;
    if (fscanf(f, "%d %d %d", &x, &y, &cal) == 3) {
        g_cur_x = clamp_int(x, 0, MAX_X);
        g_cur_y = clamp_int(y, 0, MAX_Y);
        g_calibrated = (cal != 0);
    }
    fclose(f);
}

static bool is_valid_preset_name(const char *name) {
    if (!name || !name[0]) return false;
    size_t len = strlen(name);
    if (len == 0 || len >= 32) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '_' && c != '-') return false;
    }
    return true;
}

static void save_presets_file_locked(void) {
    FILE *f = fopen(PRESETS_TMP_PATH, "w");
    if (!f) return;
    fprintf(f, "{\n");
    bool first = true;
    for (int i = 0; i < MAX_PRESETS; i++) {
        if (!g_presets[i].used) continue;
        fprintf(f, "%s  \"%s\": {\"x\": %d, \"y\": %d}",
                first ? "" : ",\n", g_presets[i].name, g_presets[i].x, g_presets[i].y);
        first = false;
    }
    fprintf(f, "\n}\n");
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(PRESETS_TMP_PATH, PRESETS_PATH);
}

static void load_presets_file(void) {
    FILE *f = fopen(PRESETS_PATH, "r");
    if (!f) return;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    int idx = 0;
    const char *p = buf;
    while (*p && idx < MAX_PRESETS) {
        const char *q1 = strchr(p, '"');
        if (!q1) break;
        const char *q2 = strchr(q1 + 1, '"');
        if (!q2) break;
        size_t klen = (size_t)(q2 - (q1 + 1));
        if (klen > 0 && klen < 32) {
            char key[36];
            memcpy(key, q1 + 1, klen);
            key[klen] = '\0';
            if (strcmp(key, "x") != 0 && strcmp(key, "y") != 0) {
                const char *brace = strchr(q2, '{');
                const char *endb = brace ? strchr(brace, '}') : NULL;
                if (brace && endb && is_valid_preset_name(key)) {
                    int px = 0, py = 0;
                    const char *xp = strstr(brace, "\"x\"");
                    const char *yp = strstr(brace, "\"y\"");
                    if (xp && xp < endb && yp && yp < endb) {
                        const char *xc = strchr(xp, ':');
                        const char *yc = strchr(yp, ':');
                        if (xc && yc) {
                            px = clamp_int(atoi(xc + 1), 0, MAX_X);
                            py = clamp_int(atoi(yc + 1), 0, MAX_Y);
                            snprintf(g_presets[idx].name, sizeof(g_presets[idx].name), "%s", key);
                            g_presets[idx].x = px;
                            g_presets[idx].y = py;
                            g_presets[idx].used = true;
                            idx++;
                        }
                    }
                    p = endb + 1;
                    continue;
                }
            }
        }
        p = q2 + 1;
    }
}

static void format_presets_json_locked(char *out, size_t cap) {
    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, cap - pos, "{");
    bool first = true;
    for (int i = 0; i < MAX_PRESETS; i++) {
        if (!g_presets[i].used) continue;
        int n = snprintf(out + pos, cap - pos, "%s\"%s\":{\"x\":%d,\"y\":%d}",
                         first ? "" : ",", g_presets[i].name, g_presets[i].x, g_presets[i].y);
        if (n < 0 || pos + (size_t)n >= cap) break;
        pos += (size_t)n;
        first = false;
    }
    snprintf(out + pos, cap - pos, "}");
}

/* ---------- Stepper execution ---------- */

/*
 * Execute relative physical steps on one axis.
 * axis == 0 -> Pan/X (REG_MUX = 1), axis == 1 -> Tilt/Y (REG_MUX = 0).
 * Returns actual steps moved in logical units (signed).
 */
static int run_axis_steps(int axis, int logical_steps, int speed, bool track_pos) {
    if (logical_steps == 0) return 0;

    int sign_mult = (axis == 0) ? PAN_SIGN : TILT_SIGN;
    int phys_steps = logical_steps * sign_mult;
    int phys_dir = (phys_steps > 0) ? 1 : -1;
    int logical_dir = (logical_steps > 0) ? 1 : -1;
    int total = abs(phys_steps);

    pin_set(REG_MUX, (axis == 0) ? 1 : 0);
    sleep_us(200);

    uint8_t *phase_ptr = (axis == 0) ? &g_pan_phase : &g_tilt_phase;
    int done = 0;

    for (int i = 0; i < total; i++) {
        if (atomic_load(&g_stop_flag) || !atomic_load(&g_running)) {
            break;
        }
        if (phys_dir > 0) {
            *phase_ptr = (uint8_t)((*phase_ptr + 1) & 7);
        } else {
            *phase_ptr = (uint8_t)((*phase_ptr + 7) & 7);
        }
        uint8_t ph = *phase_ptr;
        pin_set(REG_A, HALF_STEP_SEQ[ph][0]);
        pin_set(REG_B, HALF_STEP_SEQ[ph][1]);
        pin_set(REG_C, HALF_STEP_SEQ[ph][2]);
        pin_set(REG_D, HALF_STEP_SEQ[ph][3]);

        done += logical_dir;

        if (track_pos) {
            pthread_mutex_lock(&g_state_mtx);
            if (axis == 0) {
                g_cur_x = clamp_int(g_cur_x + logical_dir, 0, MAX_X);
            } else {
                g_cur_y = clamp_int(g_cur_y + logical_dir, 0, MAX_Y);
            }
            pthread_mutex_unlock(&g_state_mtx);
        }

        sleep_us(calc_step_delay_us(speed, i));
    }

    coils_off();
    return done;
}

static void *motor_worker_thread(void *arg) {
    (void)arg;
    while (atomic_load(&g_running)) {
        pthread_mutex_lock(&g_state_mtx);
        while (!g_has_pending && atomic_load(&g_running)) {
            pthread_cond_wait(&g_cmd_cond, &g_state_mtx);
        }
        if (!atomic_load(&g_running)) {
            pthread_mutex_unlock(&g_state_mtx);
            break;
        }
        motor_cmd_t cmd = g_pending_cmd;
        g_has_pending = false;
        g_moving = true;
        g_speed = cmd.speed;
        atomic_store(&g_stop_flag, 0);
        pthread_mutex_unlock(&g_state_mtx);

        if (cmd.type == CMD_HOME) {
            bool do_cal = cmd.calibrate;
            pthread_mutex_lock(&g_state_mtx);
            if (!g_calibrated) do_cal = true;
            int cur_x = g_cur_x;
            int cur_y = g_cur_y;
            pthread_mutex_unlock(&g_state_mtx);

            if (do_cal) {
                /* Sweep to physical (0,0) corner, then seek center (MAX_X/2, MAX_Y/2) */
                run_axis_steps(0, -MAX_SINGLE_DX, cmd.speed, false);
                if (!atomic_load(&g_stop_flag)) {
                    run_axis_steps(1, -MAX_SINGLE_DY, cmd.speed, false);
                }
                if (!atomic_load(&g_stop_flag)) {
                    pthread_mutex_lock(&g_state_mtx);
                    g_cur_x = 0;
                    g_cur_y = 0;
                    pthread_mutex_unlock(&g_state_mtx);

                    run_axis_steps(0, MAX_X / 2, cmd.speed, true);
                    if (!atomic_load(&g_stop_flag)) {
                        run_axis_steps(1, MAX_Y / 2, cmd.speed, true);
                    }
                    if (!atomic_load(&g_stop_flag)) {
                        pthread_mutex_lock(&g_state_mtx);
                        g_cur_x = MAX_X / 2;
                        g_cur_y = MAX_Y / 2;
                        g_calibrated = true;
                        pthread_mutex_unlock(&g_state_mtx);
                    }
                }
            } else {
                int dx = (MAX_X / 2) - cur_x;
                int dy = (MAX_Y / 2) - cur_y;
                run_axis_steps(0, dx, cmd.speed, true);
                if (!atomic_load(&g_stop_flag)) {
                    run_axis_steps(1, dy, cmd.speed, true);
                }
            }
        } else if (cmd.type == CMD_MOVE || cmd.type == CMD_GOTO) {
            int dx = cmd.dx;
            int dy = cmd.dy;
            pthread_mutex_lock(&g_state_mtx);
            if (cmd.type == CMD_GOTO) {
                dx = clamp_int(cmd.target_x, 0, MAX_X) - g_cur_x;
                dy = clamp_int(cmd.target_y, 0, MAX_Y) - g_cur_y;
            } else if (g_calibrated) {
                int tx = clamp_int(g_cur_x + dx, 0, MAX_X);
                int ty = clamp_int(g_cur_y + dy, 0, MAX_Y);
                dx = tx - g_cur_x;
                dy = ty - g_cur_y;
            }
            pthread_mutex_unlock(&g_state_mtx);

            dx = clamp_int(dx, -MAX_SINGLE_DX, MAX_SINGLE_DX);
            dy = clamp_int(dy, -MAX_SINGLE_DY, MAX_SINGLE_DY);

            /* Pan (X) first with REG_MUX=1, then Tilt (Y) with REG_MUX=0 */
            run_axis_steps(0, dx, cmd.speed, true);
            if (!atomic_load(&g_stop_flag)) {
                run_axis_steps(1, dy, cmd.speed, true);
            }
        }

        coils_off();

        pthread_mutex_lock(&g_state_mtx);
        g_moving = false;
        g_done_seq = cmd.seq;
        save_pos_cache(g_cur_x, g_cur_y, g_calibrated);
        pthread_cond_broadcast(&g_done_cond);
        pthread_mutex_unlock(&g_state_mtx);
    }
    coils_off();
    return NULL;
}

static void submit_and_wait_motor(motor_cmd_t cmd, int *out_x, int *out_y, bool *out_cal) {
    pthread_mutex_lock(&g_state_mtx);
    /* Supersede any in-flight move immediately */
    if (g_moving) {
        atomic_store(&g_stop_flag, 1);
    }
    cmd.seq = g_next_seq++;
    g_pending_cmd = cmd;
    g_has_pending = true;
    pthread_cond_signal(&g_cmd_cond);

    while (g_done_seq < cmd.seq && atomic_load(&g_running)) {
        pthread_cond_wait(&g_done_cond, &g_state_mtx);
    }
    if (out_x) *out_x = g_cur_x;
    if (out_y) *out_y = g_cur_y;
    if (out_cal) *out_cal = g_calibrated;
    pthread_mutex_unlock(&g_state_mtx);
}

/* ---------- Network / System Helpers ---------- */

static void get_self_ip(char *out, size_t cap) {
    snprintf(out, cap, "%s", DEFAULT_IP);
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0) return;

    const char *prefs[2] = {"wlan0", "eth0"};
    for (int p = 0; p < 2; p++) {
        for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            if (strcmp(ifa->ifa_name, prefs[p]) != 0) continue;
            struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
            const char *s = inet_ntoa(sin->sin_addr);
            if (s && strcmp(s, "127.0.0.1") != 0) {
                snprintf(out, cap, "%s", s);
                freeifaddrs(ifap);
                return;
            }
        }
    }
    freeifaddrs(ifap);
}

static void get_self_mac(char *out, size_t cap) {
    snprintf(out, cap, "%s", DEFAULT_MAC);
    FILE *f = fopen(MAC_SYSFS_PATH, "r");
    if (!f) return;
    char buf[32];
    if (fgets(buf, sizeof(buf), f)) {
        size_t len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ')) {
            buf[--len] = '\0';
        }
        if (len >= 17) snprintf(out, cap, "%s", buf);
    }
    fclose(f);
}

static bool get_default_gateway(struct in_addr *out_gw) {
    FILE *f = fopen("/proc/net/route", "r");
    if (!f) return false;
    char line[256];
    /* Skip header */
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return false;
    }
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        char iface[32];
        unsigned long dest = 0, gw = 0, flags = 0;
        if (sscanf(line, "%31s %lx %lx %lx", iface, &dest, &gw, &flags) == 4) {
            if (dest == 0 && (flags & 0x2) && gw != 0) {
                out_gw->s_addr = (in_addr_t)gw;
                found = true;
                break;
            }
        }
    }
    fclose(f);
    return found;
}

static bool read_night_gpio(void) {
    FILE *f = fopen(GPIO_NIGHT_PATH, "r");
    if (!f) return false;
    int ch = fgetc(f);
    fclose(f);
    return (ch == '1');
}

static int call_majestic_http(const char *path, int *out_status) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(80);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }

    char req[256];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", path);
    if (send(fd, req, (size_t)rlen, 0) < 0) {
        close(fd);
        return -1;
    }

    char resp[512];
    ssize_t n = recv(fd, resp, sizeof(resp) - 1, 0);
    close(fd);
    if (n <= 0) return -1;
    resp[n] = '\0';

    int code = 0;
    if (sscanf(resp, "HTTP/%*d.%*d %d", &code) == 1 && out_status) {
        *out_status = code;
    }
    return 0;
}

/* ---------- UDP Beacon Thread ---------- */

static void *beacon_thread(void *arg) {
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return NULL;

    while (atomic_load(&g_running)) {
        struct in_addr gw;
        if (get_default_gateway(&gw)) {
            char ip[32], mac[32], payload[512];
            get_self_ip(ip, sizeof(ip));
            get_self_mac(mac, sizeof(mac));
            bool night = read_night_gpio();

            pthread_mutex_lock(&g_state_mtx);
            int x = g_cur_x;
            int y = g_cur_y;
            bool moving = g_moving;
            bool cal = g_calibrated;
            pthread_mutex_unlock(&g_state_mtx);

            int plen = snprintf(
                payload, sizeof(payload),
                "{\"type\":\"cmcc_v2_beacon\",\"mac\":\"%s\",\"ip\":\"%s\","
                "\"httpPort\":80,\"rtspPort\":554,\"ptzPort\":%d,"
                "\"x\":%d,\"y\":%d,\"maxX\":%d,\"maxY\":%d,"
                "\"moving\":%s,\"night\":%s,\"calibrated\":%s}",
                mac, ip, HTTP_PORT, x, y, MAX_X, MAX_Y,
                moving ? "true" : "false",
                night ? "true" : "false",
                cal ? "true" : "false"
            );

            struct sockaddr_in dst;
            memset(&dst, 0, sizeof(dst));
            dst.sin_family = AF_INET;
            dst.sin_port = htons(BEACON_PORT);
            dst.sin_addr = gw;
            sendto(sock, payload, (size_t)plen, 0, (struct sockaddr *)&dst, sizeof(dst));
        }

        for (int i = 0; i < BEACON_INTERVAL * 10 && atomic_load(&g_running); i++) {
            struct timespec ts = {0, 100000000L}; /* 100ms */
            nanosleep(&ts, NULL);
        }
    }
    close(sock);
    return NULL;
}

/* ---------- HTTP Parsing & Request Handling ---------- */

static void url_decode(char *dst, const char *src, size_t cap) {
    size_t di = 0;
    for (size_t si = 0; src[si] && di + 1 < cap; si++) {
        if (src[si] == '%' && isxdigit((unsigned char)src[si + 1]) && isxdigit((unsigned char)src[si + 2])) {
            char hex[3] = { src[si + 1], src[si + 2], '\0' };
            dst[di++] = (char)strtol(hex, NULL, 16);
            si += 2;
        } else if (src[si] == '+') {
            dst[di++] = ' ';
        } else {
            dst[di++] = src[si];
        }
    }
    dst[di] = '\0';
}

static bool get_query_param(const char *qs, const char *key, char *out, size_t cap) {
    if (!qs || !*qs) return false;
    size_t klen = strlen(key);
    const char *p = qs;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t part_len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', part_len);
        if (eq && (size_t)(eq - p) == klen && strncmp(p, key, klen) == 0) {
            size_t vlen = part_len - klen - 1;
            char raw[256];
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
            memcpy(raw, eq + 1, vlen);
            raw[vlen] = '\0';
            url_decode(out, raw, cap);
            return true;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

static void send_http_json(int fd, int status, const char *status_text, const char *body) {
    char hdr[512];
    size_t blen = strlen(body);
    int hlen = snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n",
        status, status_text, blen
    );
    send(fd, hdr, (size_t)hlen, MSG_NOSIGNAL);
    send(fd, body, blen, MSG_NOSIGNAL);
}

static void handle_client(int cfd) {
    struct timeval tv = {5, 0};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char buf[4096];
    ssize_t total = 0;
    char *hdr_end = NULL;
    while (total < (ssize_t)sizeof(buf) - 1) {
        ssize_t n = recv(cfd, buf + total, sizeof(buf) - 1 - (size_t)total, 0);
        if (n <= 0) break;
        total += n;
        buf[total] = '\0';
        hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (total <= 0) {
        close(cfd);
        return;
    }

    if (hdr_end) {
        char *cl = strcasestr(buf, "Content-Length:");
        if (cl && cl < hdr_end) {
            long content_len = strtol(cl + 15, NULL, 10);
            if (content_len > 0 && content_len < 2048) {
                ssize_t have_body = total - (hdr_end + 4 - buf);
                while (have_body < content_len && total < (ssize_t)sizeof(buf) - 1) {
                    ssize_t n = recv(cfd, buf + total, sizeof(buf) - 1 - (size_t)total, 0);
                    if (n <= 0) break;
                    total += n;
                    have_body += n;
                }
                buf[total] = '\0';
            }
        }
    }

    char method[16] = {0}, target[1024] = {0};
    if (sscanf(buf, "%15s %1023s", method, target) != 2) {
        send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"bad_request\"}");
        close(cfd);
        return;
    }

    /* Extract path and query string; also check POST form body if query is empty */
    char path[256] = {0};
    char qs[1024] = {0};
    char *qmark = strchr(target, '?');
    if (qmark) {
        size_t plen = (size_t)(qmark - target);
        if (plen >= sizeof(path)) plen = sizeof(path) - 1;
        memcpy(path, target, plen);
        path[plen] = '\0';
        snprintf(qs, sizeof(qs), "%s", qmark + 1);
    } else {
        snprintf(path, sizeof(path), "%s", target);
    }

    /* Append URL-encoded POST body to qs if present */
    char *body_ptr = strstr(buf, "\r\n\r\n");
    if (body_ptr && strcmp(method, "POST") == 0) {
        body_ptr += 4;
        if (*body_ptr && strchr(body_ptr, '=')) {
            if (qs[0]) {
                size_t cur = strlen(qs);
                snprintf(qs + cur, sizeof(qs) - cur, "&%s", body_ptr);
            } else {
                snprintf(qs, sizeof(qs), "%s", body_ptr);
            }
        }
    }

    if (strcmp(method, "OPTIONS") == 0) {
        send_http_json(cfd, 200, "OK", "{\"ok\":true}");
        close(cfd);
        return;
    }

    if (strcmp(path, "/status") == 0) {
        char ip[32], mac[32], json[512];
        get_self_ip(ip, sizeof(ip));
        get_self_mac(mac, sizeof(mac));
        bool night = read_night_gpio();

        pthread_mutex_lock(&g_state_mtx);
        int x = g_cur_x;
        int y = g_cur_y;
        bool moving = g_moving;
        int speed = g_speed;
        bool cal = g_calibrated;
        pthread_mutex_unlock(&g_state_mtx);

        snprintf(
            json, sizeof(json),
            "{\"ok\":true,\"x\":%d,\"y\":%d,\"maxX\":%d,\"maxY\":%d,"
            "\"moving\":%s,\"speed\":%d,\"calibrated\":%s,\"night\":%s,"
            "\"ip\":\"%s\",\"mac\":\"%s\",\"rtspUrl\":\"rtsp://%s:554/stream=0\"}",
            x, y, MAX_X, MAX_Y,
            moving ? "true" : "false", speed,
            cal ? "true" : "false", night ? "true" : "false",
            ip, mac, ip
        );
        send_http_json(cfd, 200, "OK", json);
        close(cfd);
        return;
    }

    if (strcmp(path, "/stop") == 0) {
        atomic_store(&g_stop_flag, 1);
        pthread_mutex_lock(&g_state_mtx);
        if (g_has_pending) {
            g_has_pending = false;
            g_done_seq = g_pending_cmd.seq;
            pthread_cond_broadcast(&g_done_cond);
        }
        /* Wait briefly for active step loop to break and drop coils */
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 50000000L; /* 50ms */
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
        while (g_moving) {
            if (pthread_cond_timedwait(&g_done_cond, &g_state_mtx, &deadline) == ETIMEDOUT) {
                break;
            }
        }
        pthread_mutex_unlock(&g_state_mtx);
        coils_off();
        send_http_json(cfd, 200, "OK", "{\"ok\":true}");
        close(cfd);
        return;
    }

    if (strcmp(path, "/move") == 0) {
        char val[64];
        int dx = 0, dy = 0;
        int steps = 200;
        int speed = DEFAULT_SPEED;

        if (get_query_param(qs, "steps", val, sizeof(val))) {
            steps = atoi(val);
            if (steps < 0) steps = -steps;
        }
        if (get_query_param(qs, "speed", val, sizeof(val))) {
            speed = clamp_int(atoi(val), 100, 1200);
        }
        if (get_query_param(qs, "dir", val, sizeof(val))) {
            if (strcmp(val, "left") == 0) dx = -steps;
            else if (strcmp(val, "right") == 0) dx = steps;
            else if (strcmp(val, "up") == 0) dy = steps;
            else if (strcmp(val, "down") == 0) dy = -steps;
            else {
                send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"invalid_dir\"}");
                close(cfd);
                return;
            }
        }
        if (get_query_param(qs, "dx", val, sizeof(val))) dx = atoi(val);
        if (get_query_param(qs, "dy", val, sizeof(val))) dy = atoi(val);

        dx = clamp_int(dx, -MAX_SINGLE_DX, MAX_SINGLE_DX);
        dy = clamp_int(dy, -MAX_SINGLE_DY, MAX_SINGLE_DY);

        int prev_x, prev_y;
        pthread_mutex_lock(&g_state_mtx);
        prev_x = g_cur_x;
        prev_y = g_cur_y;
        if (g_calibrated) {
            dx = clamp_int(prev_x + dx, 0, MAX_X) - prev_x;
            dy = clamp_int(prev_y + dy, 0, MAX_Y) - prev_y;
        }
        pthread_mutex_unlock(&g_state_mtx);

        motor_cmd_t cmd = {0};
        cmd.type = CMD_MOVE;
        cmd.dx = dx;
        cmd.dy = dy;
        cmd.speed = speed;

        int new_x = prev_x, new_y = prev_y;
        submit_and_wait_motor(cmd, &new_x, &new_y, NULL);

        char json[256];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"dx\":%d,\"dy\":%d,\"x\":%d,\"y\":%d}",
                 dx, dy, new_x, new_y);
        send_http_json(cfd, 200, "OK", json);
        close(cfd);
        return;
    }

    if (strcmp(path, "/home") == 0) {
        char val[64];
        bool calibrate = false;
        int speed = DEFAULT_SPEED;
        if (get_query_param(qs, "calibrate", val, sizeof(val))) {
            calibrate = (strcmp(val, "1") == 0 || strcmp(val, "true") == 0);
        }
        if (get_query_param(qs, "speed", val, sizeof(val))) {
            speed = clamp_int(atoi(val), 100, 1200);
        }

        motor_cmd_t cmd = {0};
        cmd.type = CMD_HOME;
        cmd.calibrate = calibrate;
        cmd.speed = speed;

        int nx = 0, ny = 0;
        bool cal = false;
        submit_and_wait_motor(cmd, &nx, &ny, &cal);

        char json[256];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"x\":%d,\"y\":%d,\"calibrated\":%s}",
                 nx, ny, cal ? "true" : "false");
        send_http_json(cfd, 200, "OK", json);
        close(cfd);
        return;
    }

    if (strcmp(path, "/preset") == 0) {
        char action[32] = "list", name[64] = {0};
        get_query_param(qs, "action", action, sizeof(action));
        get_query_param(qs, "name", name, sizeof(name));

        if (strcmp(action, "list") == 0) {
            char presets_json[2048], resp[2200];
            pthread_mutex_lock(&g_state_mtx);
            format_presets_json_locked(presets_json, sizeof(presets_json));
            pthread_mutex_unlock(&g_state_mtx);
            snprintf(resp, sizeof(resp), "{\"ok\":true,\"presets\":%s}", presets_json);
            send_http_json(cfd, 200, "OK", resp);
            close(cfd);
            return;
        }

        if (!is_valid_preset_name(name)) {
            send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"invalid_preset_name\"}");
            close(cfd);
            return;
        }

        if (strcmp(action, "save") == 0) {
            char presets_json[2048], resp[2200];
            pthread_mutex_lock(&g_state_mtx);
            int slot = -1;
            for (int i = 0; i < MAX_PRESETS; i++) {
                if (g_presets[i].used && strcmp(g_presets[i].name, name) == 0) {
                    slot = i;
                    break;
                }
                if (!g_presets[i].used && slot < 0) slot = i;
            }
            if (slot < 0) {
                pthread_mutex_unlock(&g_state_mtx);
                send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"presets_full\"}");
                close(cfd);
                return;
            }
            snprintf(g_presets[slot].name, sizeof(g_presets[slot].name), "%s", name);
            g_presets[slot].x = g_cur_x;
            g_presets[slot].y = g_cur_y;
            g_presets[slot].used = true;
            save_presets_file_locked();
            format_presets_json_locked(presets_json, sizeof(presets_json));
            pthread_mutex_unlock(&g_state_mtx);

            snprintf(resp, sizeof(resp), "{\"ok\":true,\"presets\":%s}", presets_json);
            send_http_json(cfd, 200, "OK", resp);
            close(cfd);
            return;
        }

        if (strcmp(action, "delete") == 0) {
            char presets_json[2048], resp[2200];
            pthread_mutex_lock(&g_state_mtx);
            for (int i = 0; i < MAX_PRESETS; i++) {
                if (g_presets[i].used && strcmp(g_presets[i].name, name) == 0) {
                    g_presets[i].used = false;
                }
            }
            save_presets_file_locked();
            format_presets_json_locked(presets_json, sizeof(presets_json));
            pthread_mutex_unlock(&g_state_mtx);

            snprintf(resp, sizeof(resp), "{\"ok\":true,\"presets\":%s}", presets_json);
            send_http_json(cfd, 200, "OK", resp);
            close(cfd);
            return;
        }

        if (strcmp(action, "goto") == 0) {
            int tx = 0, ty = 0;
            bool found = false;
            pthread_mutex_lock(&g_state_mtx);
            for (int i = 0; i < MAX_PRESETS; i++) {
                if (g_presets[i].used && strcmp(g_presets[i].name, name) == 0) {
                    tx = g_presets[i].x;
                    ty = g_presets[i].y;
                    found = true;
                    break;
                }
            }
            pthread_mutex_unlock(&g_state_mtx);

            if (!found) {
                send_http_json(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"preset_not_found\"}");
                close(cfd);
                return;
            }

            motor_cmd_t cmd = {0};
            cmd.type = CMD_GOTO;
            cmd.target_x = tx;
            cmd.target_y = ty;
            cmd.speed = DEFAULT_SPEED;
            int nx = tx, ny = ty;
            submit_and_wait_motor(cmd, &nx, &ny, NULL);

            char presets_json[2048], resp[2250];
            pthread_mutex_lock(&g_state_mtx);
            format_presets_json_locked(presets_json, sizeof(presets_json));
            pthread_mutex_unlock(&g_state_mtx);
            snprintf(resp, sizeof(resp),
                     "{\"ok\":true,\"x\":%d,\"y\":%d,\"presets\":%s}",
                     nx, ny, presets_json);
            send_http_json(cfd, 200, "OK", resp);
            close(cfd);
            return;
        }

        send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"invalid_action\"}");
        close(cfd);
        return;
    }

    if (strcmp(path, "/night") == 0) {
        char mode[16] = {0};
        if (get_query_param(qs, "mode", mode, sizeof(mode))) {
            if (strcmp(mode, "on") == 0) {
                int code = 0;
                call_majestic_http("/night/on", &code);
                pthread_mutex_lock(&g_state_mtx);
                snprintf(g_night_mode, sizeof(g_night_mode), "on");
                pthread_mutex_unlock(&g_state_mtx);
            } else if (strcmp(mode, "off") == 0) {
                int code = 0;
                call_majestic_http("/night/off", &code);
                pthread_mutex_lock(&g_state_mtx);
                snprintf(g_night_mode, sizeof(g_night_mode), "off");
                pthread_mutex_unlock(&g_state_mtx);
            } else if (strcmp(mode, "auto") == 0) {
                int code = 0;
                if (call_majestic_http("/night/auto", &code) != 0 || code >= 400) {
                    /* Fallback if Majestic doesn't expose /night/auto directly */
                    call_majestic_http("/night/off", &code);
                }
                pthread_mutex_lock(&g_state_mtx);
                snprintf(g_night_mode, sizeof(g_night_mode), "auto");
                pthread_mutex_unlock(&g_state_mtx);
            } else {
                send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"invalid_mode\"}");
                close(cfd);
                return;
            }
            struct timespec ts = {0, 150000000L}; /* 150ms for Majestic GPIO update */
            nanosleep(&ts, NULL);
        }

        bool night = read_night_gpio();
        char cur_mode[16];
        pthread_mutex_lock(&g_state_mtx);
        snprintf(cur_mode, sizeof(cur_mode), "%s", g_night_mode);
        pthread_mutex_unlock(&g_state_mtx);

        char json[128];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"night\":%s,\"mode\":\"%s\"}",
                 night ? "true" : "false", cur_mode);
        send_http_json(cfd, 200, "OK", json);
        close(cfd);
        return;
    }

    send_http_json(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"not_found\"}");
    close(cfd);
}

static void *client_thread(void *arg) {
    int cfd = *(int *)arg;
    free(arg);
    handle_client(cfd);
    return NULL;
}

static void on_signal(int sig) {
    (void)sig;
    atomic_store(&g_stop_flag, 1);
    atomic_store(&g_running, 0);
    coils_off();
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    atexit(cleanup_hw);

    if (init_hw() != 0) {
        fprintf(stderr, "ptzd: failed to initialize /dev/mem RIU hardware\n");
        return 1;
    }

    load_pos_cache();
    load_presets_file();

    pthread_t motor_tid, beacon_tid;
    if (pthread_create(&motor_tid, NULL, motor_worker_thread, NULL) != 0) {
        perror("pthread_create motor");
        return 1;
    }
    if (pthread_create(&beacon_tid, NULL, beacon_thread, NULL) != 0) {
        perror("pthread_create beacon");
        return 1;
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("socket");
        return 1;
    }
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(HTTP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind 8085");
        close(srv);
        return 1;
    }
    if (listen(srv, 16) < 0) {
        perror("listen");
        close(srv);
        return 1;
    }

    while (atomic_load(&g_running)) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int *pfd = malloc(sizeof(int));
        if (!pfd) {
            close(cfd);
            continue;
        }
        *pfd = cfd;
        pthread_t tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 128 * 1024);
        if (pthread_create(&tid, &attr, client_thread, pfd) != 0) {
            close(cfd);
            free(pfd);
        }
        pthread_attr_destroy(&attr);
    }

    close(srv);
    atomic_store(&g_stop_flag, 1);
    pthread_mutex_lock(&g_state_mtx);
    pthread_cond_broadcast(&g_cmd_cond);
    pthread_cond_broadcast(&g_done_cond);
    pthread_mutex_unlock(&g_state_mtx);

    pthread_join(motor_tid, NULL);
    pthread_join(beacon_tid, NULL);
    cleanup_hw();
    return 0;
}
