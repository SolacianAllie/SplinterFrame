// SPDX-License-Identifier: GPL-3.0-or-later

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/videodev2.h>
#include <link.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "sidecam_shm.h"

#define MAX_FD 1024

static int g_is_xr = 0;
static int g_is_comp = 0;
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_log_fd = -1;

static int (*real_open)(const char *, int, ...);
static int (*real_open64)(const char *, int, ...);
static int (*real_openat)(int, const char *, int, ...);
static int (*real_ioctl)(int, unsigned long, ...);
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);
static void *(*real_mmap64)(void *, size_t, int, int, int, off64_t);
static int (*real_close)(int);
static ssize_t (*real_read)(int, void *, size_t);

static unsigned char video_fd[MAX_FD];
static unsigned char video_dev[MAX_FD];
static unsigned char fmt_logged[MAX_FD];
static void *mmap_ptr[MAX_FD];
static size_t mmap_len[MAX_FD];
static SidecamShm *g_shm = NULL;

static void logmsg(const char *fmt, ...);

static int dmabuf_sync(int fd, uint64_t flags) {
    struct dma_buf_sync s;
    s.flags = flags;
    return (int)syscall(SYS_ioctl, fd, DMA_BUF_IOCTL_SYNC, &s);
}

static void logmsg(const char *fmt, ...) {
    if (!g_is_xr) return;
    pthread_mutex_lock(&g_log_mu);
    if (g_log_fd < 0) {
        g_log_fd = (int)syscall(SYS_openat, AT_FDCWD, "/tmp/sidecam-hook.log",
                                O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    }
    if (g_log_fd >= 0) {
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        if (n > 0) {
            if (n > (int)sizeof(buf)) n = sizeof(buf);
            ssize_t ignored = write(g_log_fd, buf, (size_t)n);
            (void)ignored;
        }
    }
    pthread_mutex_unlock(&g_log_mu);
}

static uint64_t now_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t now_monotonic_ms32(void) {
    return (uint32_t)(now_monotonic_ns() / 1000000ull);
}

/* ------------------------------------------------------------------------- */
/* vrcompositor fallback presentation
 *
 * SteamVR drops rotation-only 3DoF frames out of the system-UI scene graph
 * pass, which clears the dashboard transform and hides its scene-graph children
 * while the HMD is in IMU fallback. The panel holds a short shared-memory lease
 * for the whole fallback while Night Vision or the side mirrors are active
 * (independently of dashboard visibility) and OpenVR reports
 * TrackingResult_Fallback_RotationOnly. This preloaded hook then lets
 * VisitSystemUIRoot accept the fallback tracking state, keeps its normal
 * relatch/transform pass from being skipped, and uses the normal 6DoF
 * scene-graph visibility flag while in rotation-only fallback so the dashboard
 * and side mirrors render again. It does not force continuous relatch or alter
 * any relatch parameters. All patches are in-memory only, signature checked,
 * and restored byte-for-byte as soon as the lease is cleared or expires.
 * Normal 6DoF code paths are unchanged.
 */
#define COMP_PATCH_COUNT 6
static const uint32_t kCompOffsets[COMP_PATCH_COUNT] = {
    0xf8b04, 0xf8b08, 0xf8b30, 0xf8b3c, 0xf8b40, 0xfdde8,
};
static const uint32_t kCompOrig[COMP_PATCH_COUNT] = {
    0x7100081fu, /* cmp w0, #2 (first state gate) */
    0x540001e0u, /* b.eq proceed */
    0x54fffee1u, /* b.ne return (dashboard-mode early return) */
    0x7100081fu, /* cmp w0, #2 (second state gate) */
    0x54fffe61u, /* b.ne return */
    0x3957e800u, /* ldrb w0, [x0, #1530] (visible in 3DoF) */
};
static const uint32_t kCompPatched[COMP_PATCH_COUNT] = {
    0x71000400u, /* subs w0, w0, #1 */
    0x540001e2u, /* b.cs proceed (accept running and fallback states) */
    0xd503201fu, /* nop (do not skip the system-UI root pass) */
    0x71000400u, /* subs w0, w0, #1 */
    0x54fffe63u, /* b.cc return */
    0x3957ec00u, /* ldrb w0, [x0, #1531] (use visible-6DoF flag) */
};

static uintptr_t g_comp_base = 0;
static int g_comp_patch_ready = 0;
static NightvisionFallbackCtl *g_fallback_ctl = NULL;
static pthread_mutex_t g_comp_log_mu = PTHREAD_MUTEX_INITIALIZER;

static void comp_log(const char *fmt, ...) {
    pthread_mutex_lock(&g_comp_log_mu);
    int fd = (int)syscall(SYS_openat, AT_FDCWD, "/tmp/frame-fallback-hook.log",
                          O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0) {
        char buf[352];
        struct timespec ts = {0, 0};
        clock_gettime(CLOCK_REALTIME, &ts);
        int off = snprintf(buf, sizeof(buf), "[frame-fallback %d %lld.%03ld] ",
                           (int)getpid(), (long long)ts.tv_sec,
                           (long)(ts.tv_nsec / 1000000L));
        if (off < 0) off = 0;
        if (off > (int)sizeof(buf)) off = (int)sizeof(buf);
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(buf + off, sizeof(buf) - (size_t)off, fmt, ap);
        va_end(ap);
        if (n > 0) {
            size_t len = (size_t)off + (size_t)n;
            if (len >= sizeof(buf)) len = sizeof(buf) - 1;
            ssize_t ignored = syscall(SYS_write, fd, buf, len);
            (void)ignored;
        }
        syscall(SYS_close, fd);
    }
    pthread_mutex_unlock(&g_comp_log_mu);
}

static int comp_find_main_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    (void)data;
    if (!info->dlpi_name || info->dlpi_name[0] == '\0') {
        g_comp_base = (uintptr_t)info->dlpi_addr;
        return 1;
    }
    return 0;
}

static NightvisionFallbackCtl *comp_try_map_ctl(void) {
    if (g_fallback_ctl) return g_fallback_ctl;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, NIGHTVISION_FALLBACK_PATH,
                          O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return NULL;
    struct stat st;
    if (syscall(SYS_fstat, fd, &st) != 0) {
        syscall(SYS_close, fd);
        return NULL;
    }
    if (st.st_size < (off_t)sizeof(NightvisionFallbackCtl)) {
        if (syscall(SYS_ftruncate, fd, (off_t)sizeof(NightvisionFallbackCtl)) != 0) {
            syscall(SYS_close, fd);
            return NULL;
        }
    }
    void *p = (void *)syscall(SYS_mmap, NULL, sizeof(NightvisionFallbackCtl),
                              PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)0);
    syscall(SYS_close, fd);
    if (p == MAP_FAILED) return NULL;
    NightvisionFallbackCtl *c = (NightvisionFallbackCtl *)p;
    if (c->magic != NIGHTVISION_FALLBACK_MAGIC ||
        c->version != NIGHTVISION_FALLBACK_VERSION) {
        c->heartbeat_ms = 0;
        c->pid = 0;
        c->version = NIGHTVISION_FALLBACK_VERSION;
        __atomic_store_n(&c->magic, NIGHTVISION_FALLBACK_MAGIC, __ATOMIC_RELEASE);
    }
    g_fallback_ctl = c;
    return c;
}

static int comp_write_patch(const uint32_t *words) {
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) return 0;
    uintptr_t lo = UINTPTR_MAX;
    uintptr_t hi = 0;
    for (int i = 0; i < COMP_PATCH_COUNT; i++) {
        uintptr_t p = g_comp_base + kCompOffsets[i];
        if (p < lo) lo = p;
        if (p + sizeof(uint32_t) > hi) hi = p + sizeof(uint32_t);
    }
    uintptr_t start = lo & ~((uintptr_t)ps - 1u);
    uintptr_t end = (hi + (uintptr_t)ps - 1u) & ~((uintptr_t)ps - 1u);
    if (mprotect((void *)start, end - start, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return 0;
    }
    for (int i = 0; i < COMP_PATCH_COUNT; i++) {
        volatile uint32_t *p = (volatile uint32_t *)(g_comp_base + kCompOffsets[i]);
        __atomic_store_n(p, words[i], __ATOMIC_RELEASE);
    }
    __builtin___clear_cache((char *)start, (char *)end);
    if (mprotect((void *)start, end - start, PROT_READ | PROT_EXEC) != 0) {
        return 0;
    }
    return 1;
}

static void *comp_monitor_thread(void *arg) {
    (void)arg;
    int patched = 0;
    int fail_logged = -1;
    for (;;) {
        if (!g_fallback_ctl) g_fallback_ctl = comp_try_map_ctl();
        int active = 0;
        if (g_fallback_ctl && g_fallback_ctl->magic == NIGHTVISION_FALLBACK_MAGIC &&
            g_fallback_ctl->version == NIGHTVISION_FALLBACK_VERSION) {
            uint32_t hb = __atomic_load_n(&g_fallback_ctl->heartbeat_ms, __ATOMIC_ACQUIRE);
            if (hb != 0) {
                uint32_t age = now_monotonic_ms32() - hb;
                active = age <= NIGHTVISION_FALLBACK_LEASE_MS ? 1 : 0;
            }
        }
        if (active != patched) {
            if (comp_write_patch(active ? kCompPatched : kCompOrig)) {
                patched = active;
                fail_logged = -1;
                comp_log(active ? "fallback patch enabled\n" : "fallback patch restored\n");
            } else if (fail_logged != active) {
                fail_logged = active;
                comp_log("could not mprotect compositor text; fallback %s failed\n",
                         active ? "enable" : "restore");
            }
        }
        struct timespec ts = {0, 20 * 1000 * 1000L};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void comp_start_monitor(void) {
    dl_iterate_phdr(comp_find_main_cb, NULL);
    if (!g_comp_base) {
        comp_log("could not find main executable base; fallback disabled\n");
        return;
    }
    for (int i = 0; i < COMP_PATCH_COUNT; i++) {
        uint32_t cur = __atomic_load_n(
            (const uint32_t *)(g_comp_base + kCompOffsets[i]), __ATOMIC_ACQUIRE);
        if (cur != kCompOrig[i]) {
            comp_log("signature mismatch at +0x%x (got 0x%08x want 0x%08x); fallback disabled\n",
                     kCompOffsets[i], cur, kCompOrig[i]);
            return;
        }
    }
    g_comp_patch_ready = 1;
    g_fallback_ctl = comp_try_map_ctl();
    pthread_t th;
    if (pthread_create(&th, NULL, comp_monitor_thread, NULL) != 0) {
        g_comp_patch_ready = 0;
        comp_log("could not start monitor thread; fallback disabled\n");
        return;
    }
    pthread_detach(th);
    comp_log("monitor ready base=%lx\n", (unsigned long)g_comp_base);
}

/* ------------------------------------------------------------------------- */
/* XRService manual camera exposure
 *
 * While Night Vision is on and the panel/backend holds a fresh manual-exposure
 * lease, patch two read-only vtable entries of DeckardCaptureSource:
 *   +0x138 setVisibleCameraExposureTimeInMsAndGain (0xed0b20)
 *   +0x148 setVisibleCameraGamma (0xed0d50)
 * The wrappers force cameraSet=0 (both camera sets, i.e. all tracking cameras),
 * apply one exposure value, and hold the gain/gamma/LCG that were active when
 * manual mode was enabled. When the lease is cleared, expires, or Night Vision
 * turns off, the original vtable entries are restored byte-for-byte and the
 * wrappers forward automatic values unchanged. Only these two 8-byte function
 * pointers are ever modified; the code signature and all relevant vtable slots
 * are verified against the known XRService build before the first patch.
 */
#define XR_SLOT_LCG_GET    0x2f59f10u
#define XR_SLOT_EXP_GET    0x2f59fa8u
#define XR_SLOT_EXP_SET    0x2f59fb0u
#define XR_SLOT_GAMMA_GET  0x2f59fb8u
#define XR_SLOT_GAMMA_SET  0x2f59fc0u
#define XR_FN_LCG_GET      0xed0370u
#define XR_FN_EXP_GET      0xed0ce0u
#define XR_FN_EXP_SET      0xed0b20u
#define XR_FN_GAMMA_GET    0xed0d70u
#define XR_FN_GAMMA_SET    0xed0d50u

typedef void (*xr_set_exp_fn)(void *, int, int, float, float);
typedef void (*xr_get_exp_fn)(void *, float *, float *, unsigned char *, int);
typedef void (*xr_set_gamma_fn)(void *, float);
typedef void (*xr_get_gamma_fn)(void *, float *);
typedef int (*xr_get_lcg_fn)(void *);

static uintptr_t g_xr_base = 0;
static int g_xr_main_found = 0;
static int g_xr_exposure_ready = 0;
static NightvisionExposureCtl *g_exposure_ctl = NULL;
static uint64_t g_xr_orig_exp_slot = 0;
static uint64_t g_xr_orig_gamma_slot = 0;
static int g_xr_slot_orig_prot = -1;
static xr_set_exp_fn g_xr_orig_set_exposure = NULL;
static xr_set_gamma_fn g_xr_orig_set_gamma = NULL;
static xr_get_exp_fn g_xr_get_exposure = NULL;
static xr_get_gamma_fn g_xr_get_gamma = NULL;
static xr_get_lcg_fn g_xr_get_lcg = NULL;
static pthread_mutex_t g_xr_latch_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_xr_manual_active = 0;
static uint32_t g_xr_manual_generation = 0;
static int g_xr_latched = 0;
static uint32_t g_xr_latched_generation = 0;
static int g_xr_latched_lcg = 0;
static float g_xr_latched_gain = 4.0f;
static float g_xr_latched_gamma = 1.5f;

static int xr_find_main_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    (void)data;
    if (!info->dlpi_name || info->dlpi_name[0] == '\0') {
        g_xr_base = (uintptr_t)info->dlpi_addr;
        g_xr_main_found = 1;
        return 1;
    }
    return 0;
}

static NightvisionExposureCtl *xr_try_map_exposure_ctl(void) {
    if (g_exposure_ctl) return g_exposure_ctl;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, NIGHTVISION_EXPOSURE_PATH,
                          O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return NULL;
    struct stat st;
    if (syscall(SYS_fstat, fd, &st) != 0) {
        syscall(SYS_close, fd);
        return NULL;
    }
    if (st.st_size < (off_t)sizeof(NightvisionExposureCtl)) {
        if (syscall(SYS_ftruncate, fd, (off_t)sizeof(NightvisionExposureCtl)) != 0) {
            syscall(SYS_close, fd);
            return NULL;
        }
    }
    void *p = (void *)syscall(SYS_mmap, NULL, sizeof(NightvisionExposureCtl),
                              PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)0);
    syscall(SYS_close, fd);
    if (p == MAP_FAILED) return NULL;
    NightvisionExposureCtl *c = (NightvisionExposureCtl *)p;
    if (c->magic != NIGHTVISION_EXPOSURE_MAGIC ||
        c->version != NIGHTVISION_EXPOSURE_VERSION) {
        memset(c, 0, sizeof(*c));
        c->version = NIGHTVISION_EXPOSURE_VERSION;
        __atomic_store_n(&c->magic, NIGHTVISION_EXPOSURE_MAGIC, __ATOMIC_RELEASE);
    }
    g_exposure_ctl = c;
    return c;
}

static int xr_ctl_lease_fresh(NightvisionExposureCtl *c) {
    if (!c) return 0;
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != NIGHTVISION_EXPOSURE_MAGIC ||
        __atomic_load_n(&c->version, __ATOMIC_ACQUIRE) != NIGHTVISION_EXPOSURE_VERSION) {
        return 0;
    }
    if (__atomic_load_n(&c->enabled, __ATOMIC_ACQUIRE) == 0) return 0;
    uint32_t hb = __atomic_load_n(&c->heartbeat_ms, __ATOMIC_ACQUIRE);
    if (hb == 0) return 0;
    uint32_t age = now_monotonic_ms32() - hb;
    return age <= NIGHTVISION_EXPOSURE_LEASE_MS ? 1 : 0;
}

static int xr_manual_is_active(void) {
    return __atomic_load_n(&g_xr_manual_active, __ATOMIC_ACQUIRE);
}

static void xr_manual_set_active(int active) {
    __atomic_store_n(&g_xr_manual_active, active ? 1 : 0, __ATOMIC_RELEASE);
}

static int xr_manual_override_live(void) {
    if (!xr_manual_is_active()) return 0;
    return xr_ctl_lease_fresh(g_exposure_ctl);
}

static int xr_finite_f32(float v) {
    uint32_t b;
    memcpy(&b, &v, sizeof(b));
    return (b & 0x7f800000u) != 0x7f800000u;
}

static float xr_manual_exposure_ms(void) {
    NightvisionExposureCtl *c = g_exposure_ctl;
    uint32_t us = c ? __atomic_load_n(&c->exposure_us, __ATOMIC_ACQUIRE)
                    : NIGHTVISION_EXPOSURE_DEFAULT_US;
    if (us < NIGHTVISION_EXPOSURE_MIN_US) us = NIGHTVISION_EXPOSURE_MIN_US;
    if (us > NIGHTVISION_EXPOSURE_MAX_US) us = NIGHTVISION_EXPOSURE_MAX_US;
    return (float)us / 1000.0f;
}

static void xr_latch_locked(void *self, float fallback_gain, float fallback_gamma) {
    if (g_xr_latched && g_xr_latched_generation == g_xr_manual_generation) return;
    float exp = 0.0f, gain = 0.0f, gamma = 0.0f;
    unsigned char dummy = 0;
    if (g_xr_get_exposure) g_xr_get_exposure(self, &exp, &gain, &dummy, 0);
    if (g_xr_get_gamma) g_xr_get_gamma(self, &gamma);
    int lcg = g_xr_get_lcg ? (g_xr_get_lcg(self) & 1) : 0;
    if (!xr_finite_f32(gain) || gain <= 0.0f) {
        gain = (xr_finite_f32(fallback_gain) && fallback_gain > 0.0f) ? fallback_gain : 4.0f;
    }
    if (!xr_finite_f32(gamma) || gamma <= 0.0f) {
        gamma = (xr_finite_f32(fallback_gamma) && fallback_gamma > 0.0f) ? fallback_gamma : 1.5f;
    }
    g_xr_latched_gain = gain;
    g_xr_latched_gamma = gamma;
    g_xr_latched_lcg = lcg;
    g_xr_latched_generation = g_xr_manual_generation;
    g_xr_latched = 1;
}

__attribute__((noinline)) static void xr_exposure_setter_override(
    void *self, int lcg, int camera_set, float exposure_ms, float gain) {
    if (!g_xr_orig_set_exposure) return;
    if (xr_manual_override_live()) {
        float manual_exp = xr_manual_exposure_ms();
        pthread_mutex_lock(&g_xr_latch_mu);
        if (xr_manual_is_active() && xr_ctl_lease_fresh(g_exposure_ctl)) {
            xr_latch_locked(self, gain, 0.0f);
            int manual_lcg = g_xr_latched_lcg;
            float manual_gain = g_xr_latched_gain;
            pthread_mutex_unlock(&g_xr_latch_mu);
            g_xr_orig_set_exposure(self, manual_lcg, 0, manual_exp, manual_gain);
            return;
        }
        pthread_mutex_unlock(&g_xr_latch_mu);
    }
    g_xr_orig_set_exposure(self, lcg, camera_set, exposure_ms, gain);
}

__attribute__((noinline)) static void xr_gamma_setter_override(void *self, float gamma) {
    if (!g_xr_orig_set_gamma) return;
    if (xr_manual_override_live()) {
        pthread_mutex_lock(&g_xr_latch_mu);
        if (xr_manual_is_active() && xr_ctl_lease_fresh(g_exposure_ctl)) {
            xr_latch_locked(self, 0.0f, gamma);
            float manual_gamma = g_xr_latched_gamma;
            pthread_mutex_unlock(&g_xr_latch_mu);
            g_xr_orig_set_gamma(self, manual_gamma);
            return;
        }
        pthread_mutex_unlock(&g_xr_latch_mu);
    }
    g_xr_orig_set_gamma(self, gamma);
}

static int xr_exposure_signature_ok(void) {
    uintptr_t b = g_xr_base;
    uint64_t lcg_slot = __atomic_load_n((const uint64_t *)(b + XR_SLOT_LCG_GET), __ATOMIC_ACQUIRE);
    uint64_t exp_get_slot = __atomic_load_n((const uint64_t *)(b + XR_SLOT_EXP_GET), __ATOMIC_ACQUIRE);
    uint64_t exp_set_slot = __atomic_load_n((const uint64_t *)(b + XR_SLOT_EXP_SET), __ATOMIC_ACQUIRE);
    uint64_t gamma_get_slot = __atomic_load_n((const uint64_t *)(b + XR_SLOT_GAMMA_GET), __ATOMIC_ACQUIRE);
    uint64_t gamma_set_slot = __atomic_load_n((const uint64_t *)(b + XR_SLOT_GAMMA_SET), __ATOMIC_ACQUIRE);
    if (lcg_slot != b + XR_FN_LCG_GET || exp_get_slot != b + XR_FN_EXP_GET ||
        exp_set_slot != b + XR_FN_EXP_SET || gamma_get_slot != b + XR_FN_GAMMA_GET ||
        gamma_set_slot != b + XR_FN_GAMMA_SET) {
        logmsg("EXPOSURE signature mismatch: vtable slots lcg=%lx exp_get=%lx exp_set=%lx "
               "gamma_get=%lx gamma_set=%lx base=%lx\n",
               (unsigned long)lcg_slot, (unsigned long)exp_get_slot,
               (unsigned long)exp_set_slot, (unsigned long)gamma_get_slot,
               (unsigned long)gamma_set_slot, (unsigned long)b);
        return 0;
    }
    static const uint32_t kSetWords[4] = {
        0x6dbd23e9u, 0xa9017bfdu, 0xa9024ff4u, 0x910043fdu,
    };
    static const uint32_t kGammaWords[4] = {
        0x1e202000u, 0x54000086u, 0x1e260009u, 0x91158008u,
    };
    for (int i = 0; i < 4; i++) {
        uint32_t set_w = *(const volatile uint32_t *)(b + XR_FN_EXP_SET + (uintptr_t)i * 4u);
        uint32_t gamma_w = *(const volatile uint32_t *)(b + XR_FN_GAMMA_SET + (uintptr_t)i * 4u);
        if (set_w != kSetWords[i] || gamma_w != kGammaWords[i]) {
            logmsg("EXPOSURE signature mismatch: code words i=%d set=%08x/%08x gamma=%08x/%08x\n",
                   i, set_w, kSetWords[i], gamma_w, kGammaWords[i]);
            return 0;
        }
    }
    g_xr_orig_exp_slot = exp_set_slot;
    g_xr_orig_gamma_slot = gamma_set_slot;
    g_xr_orig_set_exposure = (xr_set_exp_fn)(uintptr_t)exp_set_slot;
    g_xr_orig_set_gamma = (xr_set_gamma_fn)(uintptr_t)gamma_set_slot;
    g_xr_get_exposure = (xr_get_exp_fn)(uintptr_t)exp_get_slot;
    g_xr_get_gamma = (xr_get_gamma_fn)(uintptr_t)gamma_get_slot;
    g_xr_get_lcg = (xr_get_lcg_fn)(uintptr_t)lcg_slot;
    return 1;
}

static int xr_page_prot(uintptr_t addr) {
    int fd = (int)syscall(SYS_openat, AT_FDCWD, "/proc/self/maps",
                          O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    char buf[16384];
    size_t used = 0;
    int result = -1;
    for (;;) {
        ssize_t n = syscall(SYS_read, fd, buf + used, sizeof(buf) - 1u - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) {
            if (used > 0) {
                buf[used] = '\0';
                char *line = buf;
                char *nl = strchr(line, '\n');
                while (line && *line) {
                    if (nl) *nl = '\0';
                    unsigned long long s = 0, e = 0;
                    char perms[8] = {0};
                    if (sscanf(line, "%llx-%llx %7s", &s, &e, perms) == 3 &&
                        addr >= (uintptr_t)s && addr < (uintptr_t)e) {
                        int prot = 0;
                        if (perms[0] == 'r') prot |= PROT_READ;
                        if (perms[1] == 'w') prot |= PROT_WRITE;
                        if (perms[2] == 'x') prot |= PROT_EXEC;
                        result = prot;
                        break;
                    }
                    if (!nl) break;
                    line = nl + 1;
                    nl = strchr(line, '\n');
                }
            }
            break;
        }
        used += (size_t)n;
        buf[used] = '\0';
        char *line = buf;
        char *nl = strchr(line, '\n');
        while (nl) {
            *nl = '\0';
            unsigned long long s = 0, e = 0;
            char perms[8] = {0};
            if (sscanf(line, "%llx-%llx %7s", &s, &e, perms) == 3 &&
                addr >= (uintptr_t)s && addr < (uintptr_t)e) {
                int prot = 0;
                if (perms[0] == 'r') prot |= PROT_READ;
                if (perms[1] == 'w') prot |= PROT_WRITE;
                if (perms[2] == 'x') prot |= PROT_EXEC;
                result = prot;
                goto done;
            }
            line = nl + 1;
            nl = strchr(line, '\n');
        }
        size_t rem = (size_t)((buf + used) - line);
        if (rem > 0) memmove(buf, line, rem);
        used = rem;
        if (used == sizeof(buf) - 1u) break;
    }
done:
    syscall(SYS_close, fd);
    return result;
}

static int xr_patch_two_slots(uintptr_t slot_a, uint64_t expect_a, uint64_t write_a,
                              uintptr_t slot_b, uint64_t expect_b, uint64_t write_b) {
    volatile uint64_t *pa = (volatile uint64_t *)slot_a;
    volatile uint64_t *pb = (volatile uint64_t *)slot_b;
    if (__atomic_load_n(pa, __ATOMIC_ACQUIRE) != expect_a ||
        __atomic_load_n(pb, __ATOMIC_ACQUIRE) != expect_b) {
        return 0;
    }
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) return 0;
    uintptr_t pa_page = slot_a & ~((uintptr_t)ps - 1u);
    uintptr_t pb_page = slot_b & ~((uintptr_t)ps - 1u);
    uintptr_t start = pa_page < pb_page ? pa_page : pb_page;
    uintptr_t end = (pa_page > pb_page ? pa_page : pb_page) + (uintptr_t)ps;
    int prot = g_xr_slot_orig_prot;
    if (prot < 0) {
        prot = xr_page_prot(slot_a);
        if (prot < 0) return 0;
        g_xr_slot_orig_prot = prot;
    }
    if (mprotect((void *)start, (size_t)(end - start), prot | PROT_WRITE) != 0) return 0;
    __atomic_store_n(pa, write_a, __ATOMIC_RELEASE);
    __atomic_store_n(pb, write_b, __ATOMIC_RELEASE);
    __builtin___clear_cache((char *)start, (char *)end);
    if (mprotect((void *)start, (size_t)(end - start), prot) != 0) {
        logmsg("EXPOSURE mprotect restore failed prot=%d errno=%d\n", prot, errno);
    }
    return 1;
}

static void *xr_exposure_monitor_thread(void *arg) {
    (void)arg;
    int patched = 0;
    int sig_logged = 0;
    int fail_logged = -1;
    for (;;) {
        if (!g_exposure_ctl) g_exposure_ctl = xr_try_map_exposure_ctl();
        NightvisionExposureCtl *c = g_exposure_ctl;
        int want = xr_ctl_lease_fresh(c);
        if (want && !patched) {
            if (!g_xr_exposure_ready) {
                if (!sig_logged) {
                    sig_logged = 1;
                    logmsg("EXPOSURE signature check failed; manual exposure disabled\n");
                }
            } else {
                uintptr_t base = g_xr_base;
                uint64_t wrapper_set = (uint64_t)(uintptr_t)&xr_exposure_setter_override;
                uint64_t wrapper_gamma = (uint64_t)(uintptr_t)&xr_gamma_setter_override;
                if (xr_patch_two_slots(base + XR_SLOT_EXP_SET, g_xr_orig_exp_slot, wrapper_set,
                                       base + XR_SLOT_GAMMA_SET, g_xr_orig_gamma_slot, wrapper_gamma)) {
                    pthread_mutex_lock(&g_xr_latch_mu);
                    g_xr_manual_generation++;
                    if (g_xr_manual_generation == 0) g_xr_manual_generation = 1;
                    g_xr_latched = 0;
                    xr_manual_set_active(1);
                    pthread_mutex_unlock(&g_xr_latch_mu);
                    patched = 1;
                    fail_logged = -1;
                    logmsg("EXPOSURE patch enabled exposure_us=%u\n",
                           (unsigned)(c ? __atomic_load_n(&c->exposure_us, __ATOMIC_ACQUIRE) : 0));
                } else if (fail_logged != 1) {
                    fail_logged = 1;
                    logmsg("EXPOSURE could not patch vtable slots\n");
                }
            }
        } else if (!want && patched) {
            pthread_mutex_lock(&g_xr_latch_mu);
            xr_manual_set_active(0);
            g_xr_latched = 0;
            pthread_mutex_unlock(&g_xr_latch_mu);
            uintptr_t base = g_xr_base;
            if (xr_patch_two_slots(base + XR_SLOT_EXP_SET,
                                   (uint64_t)(uintptr_t)&xr_exposure_setter_override,
                                   g_xr_orig_exp_slot,
                                   base + XR_SLOT_GAMMA_SET,
                                   (uint64_t)(uintptr_t)&xr_gamma_setter_override,
                                   g_xr_orig_gamma_slot)) {
                patched = 0;
                fail_logged = -1;
                logmsg("EXPOSURE patch restored\n");
            } else if (fail_logged != 0) {
                fail_logged = 0;
                logmsg("EXPOSURE could not restore vtable slots; retrying\n");
            }
        }
        if (c &&
            __atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == NIGHTVISION_EXPOSURE_MAGIC &&
            __atomic_load_n(&c->version, __ATOMIC_ACQUIRE) == NIGHTVISION_EXPOSURE_VERSION) {
            __atomic_store_n(&c->hook_pid, (uint32_t)getpid(), __ATOMIC_RELAXED);
            __atomic_store_n(&c->patch_active, (uint32_t)patched, __ATOMIC_RELEASE);
        }
        struct timespec ts = {0, 20 * 1000 * 1000L};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void xr_exposure_start_monitor(void) {
    g_xr_main_found = 0;
    g_xr_base = 0;
    dl_iterate_phdr(xr_find_main_cb, NULL);
    if (!g_xr_main_found) {
        logmsg("EXPOSURE could not find main executable base; manual exposure disabled\n");
        return;
    }
    if (!xr_exposure_signature_ok()) {
        logmsg("EXPOSURE vtable/code signature check failed; manual exposure disabled\n");
        return;
    }
    g_xr_exposure_ready = 1;
    g_exposure_ctl = xr_try_map_exposure_ctl();
    pthread_t th;
    if (pthread_create(&th, NULL, xr_exposure_monitor_thread, NULL) != 0) {
        g_xr_exposure_ready = 0;
        logmsg("EXPOSURE could not start monitor thread; manual exposure disabled\n");
        return;
    }
    pthread_detach(th);
    logmsg("EXPOSURE monitor ready base=%lx set=%lx gamma=%lx\n",
           (unsigned long)g_xr_base, (unsigned long)g_xr_orig_exp_slot,
           (unsigned long)g_xr_orig_gamma_slot);
}

static void init_shm(void) {
    if (!g_is_xr || g_shm) return;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, SIDECAM_PATH,
                          O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        logmsg("SHM open failed errno=%d\n", errno);
        return;
    }
    struct stat st;
    if (syscall(SYS_fstat, fd, &st) != 0 || st.st_size < (off_t)sizeof(SidecamShm)) {
        if (syscall(SYS_ftruncate, fd, (off_t)sizeof(SidecamShm)) != 0) {
            logmsg("SHM ftruncate failed errno=%d\n", errno);
            syscall(SYS_close, fd);
            return;
        }
    }
    void *p = (void *)syscall(SYS_mmap, NULL, sizeof(SidecamShm), PROT_READ | PROT_WRITE,
                              MAP_SHARED, fd, (off_t)0);
    syscall(SYS_close, fd);
    if (p == MAP_FAILED) {
        logmsg("SHM mmap failed errno=%d\n", errno);
        return;
    }
    SidecamShm *s = (SidecamShm *)p;
    if (s->magic != SIDECAM_MAGIC || s->version != SIDECAM_VERSION) {
        memset(s, 0, sizeof(*s));
        s->magic = SIDECAM_MAGIC;
        s->version = SIDECAM_VERSION;
    }
    s->hook_pid = (uint32_t)getpid();
    __atomic_store_n(&s->viewer_pid, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s->active, 0u, __ATOMIC_RELEASE);
    for (int i = 0; i < 2; i++) {
        s->cams[i].write_lock = 0;
        s->cams[i].seq = 0;
        s->cams[i].timestamp_ns = 0;
        s->cams[i].frame_count = 0;
        s->cams[i].width = SIDECAM_WIDTH;
        s->cams[i].height = SIDECAM_HEIGHT;
        s->cams[i].stride = SIDECAM_STRIDE;
        s->cams[i].format = 0x59455247u; /* V4L2_PIX_FMT_GREY */
        s->cams[i].bytes_used = 0;
    }
    g_shm = s;
    logmsg("SHM ready ptr=%p size=%zu version=%u\n", (void *)s, sizeof(SidecamShm), SIDECAM_VERSION);
}

__attribute__((constructor)) static void sidecam_init(void) {
    real_open = dlsym(RTLD_NEXT, "open");
    real_open64 = dlsym(RTLD_NEXT, "open64");
    real_openat = dlsym(RTLD_NEXT, "openat");
    real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    real_mmap = dlsym(RTLD_NEXT, "mmap");
    real_mmap64 = dlsym(RTLD_NEXT, "mmap64");
    real_close = dlsym(RTLD_NEXT, "close");
    real_read = dlsym(RTLD_NEXT, "read");

    char exe[256] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        char *base = strrchr(exe, '/');
        base = base ? base + 1 : exe;
        if (strcmp(base, "XRService") == 0) {
            g_is_xr = 1;
            init_shm();
            xr_exposure_start_monitor();
            logmsg("HOOK constructor pid=%d exe=%s\n", getpid(), exe);
        } else if (strcmp(base, "vrcompositor") == 0) {
            g_is_comp = 1;
            comp_start_monitor();
        }
    }
}

static int classify_path(const char *path) {
    if (!path) return 0;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (strcmp(base, "video9") == 0) return 1;   /* upper_right */
    if (strcmp(base, "video13") == 0) return 2;  /* upper_left */
    return 0;
}

static void note_fd(int fd, int dev, const char *path) {
    if (!g_is_xr || dev == 0 || fd < 0 || fd >= MAX_FD) return;
    video_fd[fd] = 1;
    video_dev[fd] = (unsigned char)dev;
    fmt_logged[fd] = 0;
    logmsg("OPEN fd=%d dev=%s path=%s\n", fd,
           dev == 1 ? "video9_upper_right" : "video13_upper_left", path);
}

int open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap);
    }
    int fd = real_open ? real_open(path, flags, mode)
                       : (int)syscall(SYS_openat, AT_FDCWD, path, flags, mode);
    int dev = classify_path(path);
    if (dev) note_fd(fd, dev, path);
    return fd;
}

int open64(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap);
    }
    int fd = real_open64 ? real_open64(path, flags, mode)
                         : (int)syscall(SYS_openat, AT_FDCWD, path, flags, mode);
    int dev = classify_path(path);
    if (dev) note_fd(fd, dev, path);
    return fd;
}

int openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap);
    }
    int fd = real_openat ? real_openat(dirfd, path, flags, mode)
                         : (int)syscall(SYS_openat, dirfd, path, flags, mode);
    int dev = classify_path(path);
    if (dev) note_fd(fd, dev, path);
    return fd;
}

int close(int fd) {
    if (fd >= 0 && fd < MAX_FD) {
        if (g_is_xr && video_fd[fd]) {
            logmsg("CLOSE video fd=%d\n", fd);
        }
        video_fd[fd] = 0;
        video_dev[fd] = 0;
        fmt_logged[fd] = 0;
    }
    return real_close ? real_close(fd) : (int)syscall(SYS_close, fd);
}

static void note_mmap(int fd, void *ret, size_t len) {
    if (!g_is_xr || fd < 0 || fd >= MAX_FD || ret == MAP_FAILED) return;
    if (len >= SIDECAM_FRAME_SIZE && len <= 4u * 1024u * 1024u) {
        __atomic_store_n(&mmap_ptr[fd], ret, __ATOMIC_RELEASE);
        __atomic_store_n(&mmap_len[fd], len, __ATOMIC_RELEASE);
    }
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    void *ret = real_mmap ? real_mmap(addr, len, prot, flags, fd, off)
                          : (void *)syscall(SYS_mmap, addr, len, prot, flags, fd, off);
    note_mmap(fd, ret, len);
    return ret;
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off64_t off) {
    void *ret = real_mmap64 ? real_mmap64(addr, len, prot, flags, fd, off)
                            : (void *)syscall(SYS_mmap, addr, len, prot, flags, fd, off);
    note_mmap(fd, ret, len);
    return ret;
}

static void write_cam_frame(int dev, const uint8_t *src, uint32_t used, uint64_t tv_ns) {
    if (!g_shm || dev < 1 || dev > 2) return;
    SidecamShm *s = g_shm;
    if (__atomic_load_n(&s->active, __ATOMIC_ACQUIRE) == 0) return;
    int slot_idx = (dev == 2) ? 0 : 1; /* 0 left, 1 right */
    SidecamCamSlot *slot = &s->cams[slot_idx];
    while (__atomic_exchange_n(&slot->write_lock, 1u, __ATOMIC_ACQUIRE) != 0) {
        sched_yield();
    }
    uint32_t seq = __atomic_load_n(&slot->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->seq, seq + 1u, __ATOMIC_RELEASE);
    uint32_t n = used;
    if (n == 0 || n > SIDECAM_FRAME_SIZE) n = SIDECAM_FRAME_SIZE;
    memcpy(slot->data, src, n);
    if (n < SIDECAM_FRAME_SIZE) memset(slot->data + n, 0, SIDECAM_FRAME_SIZE - n);
    slot->width = SIDECAM_WIDTH;
    slot->height = SIDECAM_HEIGHT;
    slot->stride = SIDECAM_STRIDE;
    slot->format = 0x59455247u;
    slot->bytes_used = n;
    slot->timestamp_ns = tv_ns;
    uint64_t fc = slot->frame_count + 1;
    slot->frame_count = fc;
    __atomic_store_n(&slot->seq, seq + 2u, __ATOMIC_RELEASE);
    s->total_frames[slot_idx] = fc;
    __atomic_store_n(&slot->write_lock, 0u, __ATOMIC_RELEASE);
}

int ioctl(int fd, unsigned long req, ...) {
    va_list ap; va_start(ap, req); void *arg = va_arg(ap, void *); va_end(ap);
    int ret = real_ioctl ? real_ioctl(fd, req, arg)
                         : (int)syscall(SYS_ioctl, fd, req, arg);
    if (g_is_xr && fd >= 0 && fd < MAX_FD && video_fd[fd]) {
        int dev = video_dev[fd];
        if (req == VIDIOC_S_FMT && !fmt_logged[fd] && arg) {
            struct v4l2_format *f = (struct v4l2_format *)arg;
            if (f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
                logmsg("S_FMT fd=%d dev=%d ret=%d fourcc=0x%08x w=%u h=%u bpl=%u size=%u planes=%u\n",
                       fd, dev, ret, f->fmt.pix_mp.pixelformat, f->fmt.pix_mp.width,
                       f->fmt.pix_mp.height, f->fmt.pix_mp.plane_fmt[0].bytesperline,
                       f->fmt.pix_mp.plane_fmt[0].sizeimage, f->fmt.pix_mp.num_planes);
                fmt_logged[fd] = 1;
            }
        }
        if (req == VIDIOC_DQBUF && ret == 0 && arg && (dev == 1 || dev == 2)) {
            struct v4l2_buffer *b = (struct v4l2_buffer *)arg;
            int active = g_shm ? __atomic_load_n(&g_shm->active, __ATOMIC_ACQUIRE) : 0;
            if (active && (b->type & 0x0f) == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE && b->m.planes) {
                uint32_t used = b->m.planes[0].bytesused;
                int mfd = (int)b->m.planes[0].m.fd;
                if (mfd >= 0 && mfd < MAX_FD) {
                    uint8_t *src = (uint8_t *)__atomic_load_n(&mmap_ptr[mfd], __ATOMIC_ACQUIRE);
                    uint32_t data_off = b->m.planes[0].data_offset;
                    if (src && used > 0) {
                        int sr0 = dmabuf_sync(mfd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
                        uint64_t tv_ns = (uint64_t)b->timestamp.tv_sec * 1000000000ull +
                                         (uint64_t)b->timestamp.tv_usec * 1000ull;
                        if (tv_ns == 0) tv_ns = now_monotonic_ns();
                        write_cam_frame(dev, src + data_off, used, tv_ns);
                        int sr1 = dmabuf_sync(mfd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
                        if (sr0 || sr1) {
                            logmsg("SYNC ERROR dev=%d mfd=%d start_ret=%d end_ret=%d\n",
                                   dev, mfd, sr0, sr1);
                        }
                    }
                }
            }
        }
    }
    return ret;
}

ssize_t read(int fd, void *buf, size_t count) {
    ssize_t ret = real_read ? real_read(fd, buf, count)
                            : (ssize_t)syscall(SYS_read, fd, buf, count);
    if (g_is_xr && fd >= 0 && fd < MAX_FD && video_fd[fd]) {
        logmsg("READ video fd=%d ret=%zd count=%zu\n", fd, ret, count);
    }
    return ret;
}
