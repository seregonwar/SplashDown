/* SPDX-License-Identifier: GPL-3.0-or-later
 * psbutton.c — press PS button once via VDA/MBus, then exit.
 *
 * PS4/PS5 note:
 *   scePadVirtualDeviceAddDevice() returns a status/error code, not a usable
 *   VDI handle. The usable handle is the MBus DeviceId printed by klog after
 *   the VDA call. This payload opens /dev/klog before AddDevice, captures the
 *   new virtual DeviceId, binds it to the foreground user, then uses that
 *   DeviceId with scePadVirtualDeviceInsertData().
 *
 *   PS4: AddDevice user=0x10000000, type=3, klog REMOTEPLAY/type=4/subType=2.
 *   PS5: AddDevice user=1,          type=3, klog type=1/subType=22.
 *
 * Build:
 *   make psbutton.elf
 *
 * If your SDK/Makefile links SCE libs explicitly, add libSceMbus as well:
 *   -lScePad -lSceUserService -lSceMbus
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifndef RTLD_NOW
#define RTLD_NOW 2
#endif
#ifndef RTLD_GLOBAL
#define RTLD_GLOBAL 0x100
#endif

#ifdef __PROSPERO__
#include <ps5/kernel.h>
#include <ps5/klog.h>
#else
#include <ps4/kernel.h>
#include <ps4/klog.h>
#endif

/* ── SCE function declarations ── */
extern int32_t sceUserServiceInitialize(void *params);
extern int32_t sceUserServiceGetInitialUser(int32_t *outUserId);
extern int32_t sceUserServiceGetForegroundUser(int32_t *outUserId) __attribute__((weak));
extern int32_t scePadInit(void);
extern int32_t scePadGetHandle(int32_t userId, int32_t type, int32_t index);
extern int32_t scePadSetProcessPrivilege(int32_t privilege);
extern int32_t scePadVirtualDeviceAddDevice(void *param, int32_t deviceType);
extern int32_t scePadVirtualDeviceDeleteDevice(int32_t handle);
extern int32_t scePadVirtualDeviceInsertData(int32_t handle, const void *padData);
extern int32_t sceKernelSendNotificationRequest(int unk0, void *req, size_t size, int unk1);

typedef int32_t (*sceMbusBindDeviceWithUserIdFn)(uint64_t deviceId, int32_t userId);
typedef int32_t (*sceMbusDisconnectDeviceFn)(uint64_t deviceId);

static sceMbusDisconnectDeviceFn g_mbusDisconnectDevice = NULL;

/* ── Button definitions ── */
#ifndef SCE_PAD_BUTTON_PS
#define SCE_PAD_BUTTON_PS      0x00010000u
#endif

/* Empirically observed on the current PS4/PS5 VDA path: the second
 * system-bit candidate from the bitprobe behaves as Cross/X. Keep this
 * local to psbutton so it does not pollute normal ScePad button mappings. */
#ifndef PSBUTTON_VDI_BUTTON_CROSS
#define PSBUTTON_VDI_BUTTON_CROSS 0x00020000u
#endif

#define VIRTUAL_DEVICE_TYPE_DUALSENSE 3

#ifndef PSBUTTON_PRE_NEUTRAL_MS
#define PSBUTTON_PRE_NEUTRAL_MS 100
#endif

#ifndef PSBUTTON_PRESS_MS
#define PSBUTTON_PRESS_MS 1500
#endif

#ifndef PSBUTTON_RELEASE_MS
#define PSBUTTON_RELEASE_MS 500
#endif

#ifndef PSBUTTON_FRAME_MS
#define PSBUTTON_FRAME_MS 33
#endif

/* Workaround for PS5 focus replacement: after the virtual controller is
 * bound, perform PS -> Cross -> PS and then immediately disconnect/delete
 * the virtual device. Set PSBUTTON_ENABLE_PS_X_PS=0 to restore single-PS mode. */
#ifndef PSBUTTON_ENABLE_PS_X_PS
#define PSBUTTON_ENABLE_PS_X_PS 1
#endif

#ifndef PSBUTTON_SECOND_PS_MS
#define PSBUTTON_SECOND_PS_MS PSBUTTON_PRESS_MS
#endif

#ifndef PSBUTTON_CROSS_MS
#define PSBUTTON_CROSS_MS 120
#endif

#ifndef PSBUTTON_BETWEEN_MS
#define PSBUTTON_BETWEEN_MS 350
#endif

#ifndef PSBUTTON_POST_SEQUENCE_MS
#define PSBUTTON_POST_SEQUENCE_MS 500
#endif

#define PSBUTTON_DIRECT_USER_FALLBACK 0x10000000
#define PSBUTTON_KLOG_TIMEOUT_MS      2500
#define PSBUTTON_PS5_KLOG_TIMEOUT_MS  1200
#define PSBUTTON_VERBOSE_KLOG_SCAN    0

/* ── ScePadData (must match Sony layout used by Ghostpad) ── */
typedef struct {
    uint16_t x;
    uint16_t y;
    uint8_t  finger;
    uint8_t  pad[3];
} ScePadTouch;

typedef struct {
    uint8_t    fingers;
    uint8_t    pad1[3];
    uint32_t   pad2;
    ScePadTouch touch[2];
} ScePadTouchData;

typedef struct {
    uint32_t buttons;
    uint8_t  lx, ly;
    uint8_t  rx, ry;
    uint8_t  l2, r2;
    uint16_t padding;
    float    quat[4];
    float    vel[3];
    float    accel[3];
    ScePadTouchData touchData;
    uint8_t  connected;
    uint8_t  _align[3];
    uint64_t timestamp;
    uint8_t  ext[16];
    uint8_t  count;
    uint8_t  unknown[15];
} ScePadData;

/* ── Toast notification ── */
typedef struct {
    char _unk[45];
    char message[3075];
} NotifyRequest;

static void notify(const char *fmt, ...) {
    NotifyRequest req;
    va_list ap;
    (void)memset(&req, 0, sizeof(req));
    va_start(ap, fmt);
    (void)vsnprintf(req.message, sizeof(req.message), fmt, ap);
    va_end(ap);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}


#define PSBUTTON_LOG_DIR  "/data/psbutton"
#define PSBUTTON_LOG_PATH "/data/psbutton/psbutton_status.log"

static int g_psbutton_log_fd = -1;
static int g_psbutton_klog_echo = 1;

static void psbutton_log_init(void) {
    (void)mkdir("/data", 0777);
    (void)mkdir(PSBUTTON_LOG_DIR, 0777);
    g_psbutton_log_fd = open(PSBUTTON_LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (g_psbutton_log_fd >= 0) {
        const char *hdr = "===== PSButton status log start =====\npath=" PSBUTTON_LOG_PATH "\n";
        (void)write(g_psbutton_log_fd, hdr, strlen(hdr));
    }
}

static void psbutton_log_close(void) {
    if (g_psbutton_log_fd >= 0) {
        const char *tail = "===== PSButton status log end =====\n";
        (void)write(g_psbutton_log_fd, tail, strlen(tail));
        (void)fsync(g_psbutton_log_fd);
        (void)close(g_psbutton_log_fd);
        g_psbutton_log_fd = -1;
    }
}

static void psbutton_log(const char *fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(msg)) n = (int)sizeof(msg) - 1;

    /* Keep normal kernel logging, but mirror everything to /data/psbutton.
     * During /dev/klog scans we temporarily disable klog echo, otherwise
     * the scanner reads its own "klog scan" lines recursively and hides
     * the real MBus events. */
    if (g_psbutton_klog_echo) {
        klog_printf("%s", msg);
    }
    if (g_psbutton_log_fd >= 0) {
        (void)write(g_psbutton_log_fd, msg, (size_t)n);
        (void)fsync(g_psbutton_log_fd);
    }
}

/* All existing klog_printf() calls below this point are mirrored to file. */
#define klog_printf psbutton_log

static int is_real_user_id(int32_t userId) {
    return userId != 0 && userId != -1;
}

static int32_t get_best_user_id(void) {
    int32_t userId = -1;
    int32_t ret = -1;

    if (sceUserServiceGetForegroundUser) {
        ret = sceUserServiceGetForegroundUser(&userId);
        klog_printf("[PSButton] GetForegroundUser: ret=0x%08x id=0x%08x\n", (uint32_t)ret, (uint32_t)userId);
        if (ret == 0 && is_real_user_id(userId)) {
            return userId;
        }
    }

    userId = -1;
    ret = sceUserServiceGetInitialUser(&userId);
    klog_printf("[PSButton] GetInitialUser: ret=0x%08x id=0x%08x\n", (uint32_t)ret, (uint32_t)userId);
    if (ret == 0 && is_real_user_id(userId)) {
        return userId;
    }

    return PSBUTTON_DIRECT_USER_FALLBACK;
}

static int32_t direct_user_for_vda(int32_t realUserId) {
    if (realUserId >= 0x10000000 && realUserId <= 0x1000000f) {
        return realUserId;
    }
    return PSBUTTON_DIRECT_USER_FALLBACK;
}

static uint64_t parse_hex_after(const char *s, const char *key) {
    const char *p = strstr(s, key);
    if (!p) return 0;
    p += strlen(key);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '=') p++;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    if (!isxdigit((unsigned char)*p)) return 0;

    uint64_t v = 0;
    while (isxdigit((unsigned char)*p)) {
        char c = *p++;
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint64_t)(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') v |= (uint64_t)(10 + c - 'A');
    }
    return v;
}

static uint64_t parse_device_id_from_line(const char *line) {
    uint64_t id = 0;

    id = parse_hex_after(line, "DeviceId");
    if (id) return id;
    id = parse_hex_after(line, "DeviceID");
    if (id) return id;
    id = parse_hex_after(line, "deviceId");
    if (id) return id;
    id = parse_hex_after(line, "deviceID");
    return id;
}

static int is_mbus_add_line(const char *line) {
    return strstr(line, "DEVICE_ADDED") || strstr(line, "eventId=1 ADD") ||
           strstr(line, " ADD,") || strstr(line, " ADD");
}

static int is_virtual_mbus_add_line(const char *line) {
    int ps4_virtual = strstr(line, "REMOTEPLAY") ||
                      strstr(line, "type:4") || strstr(line, "type=4") ||
                      strstr(line, "subType:2") || strstr(line, "subType=2") ||
                      strstr(line, "DUALSENSE") || strstr(line, "DualSense");

    /* PS5 VDA path observed from payload context:
     *   SCE_MBUS_EVENT_DEVICE_ADDED [DeviceId:...][type:1][subType:22][capabilityBattery:0]
     */
    int ps5_virtual = (strstr(line, "type:1") || strstr(line, "type=1")) &&
                      (strstr(line, "subType:22") || strstr(line, "subType=22"));

    return is_mbus_add_line(line) && (ps4_virtual || ps5_virtual);
}

static int is_interesting_klog_line(const char *line) {
    return strstr(line, "DeviceId") || strstr(line, "DeviceID") ||
           strstr(line, "deviceId") || strstr(line, "deviceID") ||
           strstr(line, "MBUS") || strstr(line, "Mbus") || strstr(line, "mbus") ||
           strstr(line, "REMOTEPLAY") || strstr(line, "DUALSENSE") ||
           strstr(line, "VDA") || strstr(line, "VirtualDevice");
}

static void drain_klog(int fd) {
    if (fd < 0) return;
    char tmp[512];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n <= 0) break;
    }
}

static int read_klog_for_vda_device(int fd, uint64_t *outDeviceId, int timeoutMs) {
    if (fd < 0 || !outDeviceId) return -1;

    char buf[512];
    char line[1024];
    size_t line_len = 0;
    uint64_t weak_add_id = 0;
    int loops = timeoutMs / 20;
    int result = -1;
    if (loops < 1) loops = 1;

    int saved_echo = g_psbutton_klog_echo;
    g_psbutton_klog_echo = 0;
    klog_printf("[PSButton] klog capture: scanning for VDA/MBus DeviceId for %d ms (file-only scan log)\n", timeoutMs);

    for (int l = 0; l < loops; l++) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(20000);
                continue;
            }
            klog_printf("[PSButton] klog read errno=%d\n", errno);
            result = -1;
            goto done;
        }
        if (n == 0) {
            usleep(20000);
            continue;
        }

        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\r') continue;
            if (c == '\n' || line_len + 1 >= sizeof(line)) {
                line[line_len] = 0;
                if (PSBUTTON_VERBOSE_KLOG_SCAN && line_len && is_interesting_klog_line(line)) {
                    klog_printf("[PSButton] klog scan: %s\n", line);
                }

                uint64_t id = parse_device_id_from_line(line);
                if (id && is_virtual_mbus_add_line(line)) {
                    *outDeviceId = id;
                    klog_printf("[PSButton] klog VDA strong candidate line: %s\n", line);
                    result = 0;
                    goto done;
                }
                if (id && is_mbus_add_line(line) && !weak_add_id) {
                    weak_add_id = id;
                    klog_printf("[PSButton] klog VDA weak ADD candidate id=0x%llx line: %s\n",
                                (unsigned long long)weak_add_id, line);
                }
                line_len = 0;
                continue;
            }
            line[line_len++] = c;
        }
    }

    if (weak_add_id) {
        *outDeviceId = weak_add_id;
        klog_printf("[PSButton] klog accepting weak ADD candidate DeviceId=0x%llx\n",
                    (unsigned long long)weak_add_id);
        result = 0;
        goto done;
    }

    klog_printf("[PSButton] klog capture: no VDA/MBus DeviceId found\n");
    result = -1;

done:
    g_psbutton_klog_echo = saved_echo;
    return result;
}

static sceMbusBindDeviceWithUserIdFn resolve_mbus_bind(void) {
    void *h = NULL;
    sceMbusBindDeviceWithUserIdFn fn = NULL;
    const int flags = RTLD_NOW | RTLD_GLOBAL;

    /*
     * Short names can fail in payload context even when the module exists.
     * Use the absolute system path first: this is the form that works in
     * Ghostpad and it also satisfies libScePad's unresolved libSceMbus PRX
     * imports before we call scePadInit().
     */
    h = dlopen("/system/common/lib/libSceMbus.sprx", flags);
    if (!h) h = dlopen("/system/common/lib/libSceMbus", flags);
    if (!h) h = dlopen("libSceMbus.sprx", flags);
    if (!h) h = dlopen("libSceMbus", flags);
    if (!h) {
        klog_printf("[PSButton] FATAL: dlopen(libSceMbus) failed; refusing to call scePad*\n");
        return NULL;
    }

    fn = (sceMbusBindDeviceWithUserIdFn)dlsym(h, "sceMbusBindDeviceWithUserId");
    g_mbusDisconnectDevice = (sceMbusDisconnectDeviceFn)dlsym(h, "sceMbusDisconnectDevice");
    klog_printf("[PSButton] dlsym(sceMbusBindDeviceWithUserId)=%p disconnect=%p\n",
                (void *)fn, (void *)g_mbusDisconnectDevice);
    if (!fn) {
        klog_printf("[PSButton] FATAL: sceMbusBindDeviceWithUserId unresolved; refusing to call scePad*\n");
    }
    return fn;
}

static void fill_neutral(ScePadData *pad) {
    (void)memset(pad, 0, sizeof(*pad));
    pad->lx = 128;
    pad->ly = 128;
    pad->rx = 128;
    pad->ry = 128;
    pad->quat[3] = 1.0f;
    pad->connected = 1;
}

static int send_vdi_frames(int32_t handle, uint32_t buttons, int duration_ms, const char *label) {
    ScePadData pad;
    int frames = 0;
    int last_ret = 0;

    if (duration_ms < PSBUTTON_FRAME_MS) duration_ms = PSBUTTON_FRAME_MS;
    fill_neutral(&pad);
    pad.buttons = buttons;

    for (int elapsed = 0; elapsed < duration_ms; elapsed += PSBUTTON_FRAME_MS) {
        last_ret = scePadVirtualDeviceInsertData(handle, &pad);
        frames++;
        usleep(PSBUTTON_FRAME_MS * 1000);
    }

    klog_printf("[PSButton] %s mask=0x%08x duration=%dms frames=%d last_ret=0x%08x\n",
                label ? label : "VDI frames", (uint32_t)buttons, duration_ms, frames, (uint32_t)last_ret);
    return last_ret;
}

static int send_neutral_frames(int32_t handle, int duration_ms, const char *label) {
    return send_vdi_frames(handle, 0, duration_ms, label ? label : "neutral");
}


typedef struct {
    int32_t f[8];
} PsButtonVdaParam32;

static void init_vda_param32(PsButtonVdaParam32 *p, int32_t userId) {
    for (int i = 0; i < 8; i++) p->f[i] = (int32_t)0xdeadbeef;
    p->f[0] = 32;
    p->f[1] = userId;
}

static void log_vda_param32(const char *tag, int32_t ret, const PsButtonVdaParam32 *p) {
    klog_printf("[PSButton] %s ret=0x%08x f[0..7]=0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x\n",
                tag, (uint32_t)ret,
                (uint32_t)p->f[0], (uint32_t)p->f[1], (uint32_t)p->f[2], (uint32_t)p->f[3],
                (uint32_t)p->f[4], (uint32_t)p->f[5], (uint32_t)p->f[6], (uint32_t)p->f[7]);
}


int main(void) {
    psbutton_log_init();
    klog_printf("[PSButton] persistent status log: %s\n", PSBUTTON_LOG_PATH);
#ifdef __PROSPERO__
    klog_printf("[PSButton] platform=PROSPERO/PS5\n");
#else
    klog_printf("[PSButton] platform=ORBIS/PS4\n");
#endif
    notify("PSButton: start");

    /* ── Elevate credentials ── */
    pid_t mypid = getpid();
    uint8_t caps[16];
    (void)memset(caps, 0xFF, sizeof(caps));
    kernel_set_ucred_authid(mypid, 0x3800000000010003L);
    kernel_set_ucred_caps(mypid, caps);
    klog_printf("[PSButton] credentials elevated\n");

    int klog_fd = open("/dev/klog", O_RDONLY | O_NONBLOCK);
    if (klog_fd >= 0) {
        klog_printf("[PSButton] opened /dev/klog for VDA DeviceId capture\n");
        drain_klog(klog_fd);
    } else {
        klog_printf("[PSButton] open(/dev/klog) failed errno=%d; VDA DeviceId capture disabled\n", errno);
    }

    /* ── User service ── */
    int32_t ret = sceUserServiceInitialize(NULL);
    klog_printf("[PSButton] sceUserServiceInitialize: 0x%08x\n", (uint32_t)ret);

    int32_t userId = get_best_user_id();
    int32_t directUserId = direct_user_for_vda(userId);
    klog_printf("[PSButton] realUserId=0x%08x directUserId=0x%08x\n", (uint32_t)userId, (uint32_t)directUserId);

    /*
     * libScePad has unresolved imports into libSceMbus on this target.
     * Load/resolve MBus BEFORE any scePad* call, otherwise scePadInit() can
     * fatal with PRX_NOT_RESOLVED_FUNCTION.
     */
    sceMbusBindDeviceWithUserIdFn mbusBind = resolve_mbus_bind();
    if (!mbusBind) {
        /*
         * Calling any scePad* function now can fatal with
         * PRX_NOT_RESOLVED_FUNCTION, as shown by the crash log. Exit cleanly
         * before touching libScePad.
         */
        notify("PSButton: ERROR libSceMbus missing");
        if (klog_fd >= 0) close(klog_fd);
        psbutton_log_close();
        return 1;
    }

    /* ── Pad init ── */
    ret = scePadSetProcessPrivilege(1);
    klog_printf("[PSButton] scePadSetProcessPrivilege(1): 0x%08x\n", (uint32_t)ret);
    ret = scePadInit();
    klog_printf("[PSButton] scePadInit: 0x%08x\n", (uint32_t)ret);

    /* Diagnostic only: a real scePad handle is NOT a VDI handle. */
    for (int type = 0; type <= 3; type += 3) {
        for (int idx = 0; idx < 2; idx++) {
            int32_t h = scePadGetHandle(userId, type, idx);
            klog_printf("[PSButton] diag scePadGetHandle(type=%d,idx=%d): 0x%08x\n", type, idx, (uint32_t)h);
        }
    }

    /* Pre-clean low-numbered orphan virtual handles from previous runs. */
    for (int dh = 0; dh < 64; dh++) {
        scePadVirtualDeviceDeleteDevice(dh);
    }

    int32_t handle = -1;
    uint64_t deviceId = 0;
    int vda_handle_owned = 0;

#ifdef __PROSPERO__
    {
        /* Final PS5 path, validated on PROSPERO:
         *   AddDevice user=1, type=3, size=32
         *   AddDevice may return 0x803b0006 but still creates an MBus device.
         *   The real VDI handle is the klog DeviceId (type=1/subType=22).
         */
        PsButtonVdaParam32 vdp;
        init_vda_param32(&vdp, 1);
        klog_printf("[PSButton] PS5 VDA AddDevice: user=0x00000001 type=%d size=32\n",
                    VIRTUAL_DEVICE_TYPE_DUALSENSE);
        ret = scePadVirtualDeviceAddDevice(&vdp, VIRTUAL_DEVICE_TYPE_DUALSENSE);
        log_vda_param32("PS5 VDA AddDevice", ret, &vdp);

        if (klog_fd >= 0 && read_klog_for_vda_device(klog_fd, &deviceId, PSBUTTON_PS5_KLOG_TIMEOUT_MS) == 0) {
            handle = (int32_t)(deviceId & 0xffffffffu);
            vda_handle_owned = 1;
            klog_printf("[PSButton] captured PS5 MBus DeviceId=0x%llx handle=0x%08x\n",
                        (unsigned long long)deviceId, (uint32_t)handle);
        }

        if (handle < 0) {
            for (int i = 2; i < 8; i++) {
                if (vdp.f[i] != 0 && vdp.f[i] != -1 && vdp.f[i] != (int32_t)0xdeadbeef) {
                    handle = vdp.f[i];
                    deviceId = (uint32_t)handle;
                    vda_handle_owned = 1;
                    klog_printf("[PSButton] fallback handle from PS5 vdp.f[%d]=0x%08x\n",
                                i, (uint32_t)handle);
                    break;
                }
            }
        }
    }
#else
    struct {
        int32_t size;
        int32_t userId;
        int32_t pad[6];
    } vd_param;

    (void)memset(&vd_param, 0, sizeof(vd_param));
    vd_param.size   = (int32_t)sizeof(vd_param);
    vd_param.userId = directUserId;
    for (int i = 0; i < 6; i++) vd_param.pad[i] = (int32_t)0xdeadbeef;

    klog_printf("[PSButton] VDA AddDevice: size=%d userId=0x%08x type=%d\n",
                vd_param.size, (uint32_t)vd_param.userId, VIRTUAL_DEVICE_TYPE_DUALSENSE);
    ret = scePadVirtualDeviceAddDevice(&vd_param, VIRTUAL_DEVICE_TYPE_DUALSENSE);
    klog_printf("[PSButton] VDA ret=0x%08x pad[0..3]=0x%08x 0x%08x 0x%08x 0x%08x\n",
                (uint32_t)ret, (uint32_t)vd_param.pad[0], (uint32_t)vd_param.pad[1],
                (uint32_t)vd_param.pad[2], (uint32_t)vd_param.pad[3]);

    if (klog_fd >= 0 && read_klog_for_vda_device(klog_fd, &deviceId, PSBUTTON_KLOG_TIMEOUT_MS) == 0) {
        handle = (int32_t)(deviceId & 0xffffffffu);
        vda_handle_owned = 1;
        klog_printf("[PSButton] captured MBus DeviceId=0x%llx handle=0x%08x\n",
                    (unsigned long long)deviceId, (uint32_t)handle);
    }

    if (handle < 0) {
        for (int i = 0; i < 6; i++) {
            if (vd_param.pad[i] > 0 && vd_param.pad[i] != (int32_t)0xdeadbeef) {
                handle = vd_param.pad[i];
                deviceId = (uint32_t)handle;
                vda_handle_owned = 1;
                klog_printf("[PSButton] fallback handle from vd_param.pad[%d]=0x%08x\n", i, (uint32_t)handle);
                break;
            }
        }
    }
#endif

    if (handle < 0) {
        klog_printf("[PSButton] ERROR: no VDA/MBus handle available\n");
        notify("PSButton: ERROR no VDA handle");
        goto fail_cleanup;
    }

    if (mbusBind && deviceId) {
        ret = mbusBind(deviceId, userId);
        klog_printf("[PSButton] sceMbusBindDeviceWithUserId(0x%llx,0x%08x): 0x%08x\n",
                    (unsigned long long)deviceId, (uint32_t)userId, (uint32_t)ret);
    } else {
        klog_printf("[PSButton] MBus bind skipped: fn=%p deviceId=0x%llx\n",
                    (void *)mbusBind, (unsigned long long)deviceId);
    }

    ScePadData pad;
    fill_neutral(&pad);

    ret = scePadVirtualDeviceInsertData(handle, &pad);
    klog_printf("[PSButton] neutral InsertData handle=0x%08x ret=0x%08x\n", (uint32_t)handle, (uint32_t)ret);
    if (ret < 0) {
        notify("PSButton: InsertData failed 0x%x", (uint32_t)ret);
        goto fail_cleanup;
    }

    klog_printf("[PSButton] using VDI handle=0x%08x\n", (uint32_t)handle);
    notify("PSButton: VDI 0x%x", (uint32_t)handle);

    /* ── Press sequence.
     * Empirically confirmed on PS4 and PS5 VDA paths:
     *   0x00010000 = PS
     *   0x00020000 = Cross/X on this VDI path
     *
     * PS5 focus workaround: PS -> Cross -> PS, then disconnect/delete the
     * transient virtual device so the physical controller can remain primary.
     */
#if PSBUTTON_ENABLE_PS_X_PS
    notify("PSButton: PS-X-PS sequence");
    klog_printf("[PSButton] sequence=PS_X_PS pre=%dms ps1=%dms gap=%dms x=%dms ps2=%dms post=%dms frame=%dms\n",
                PSBUTTON_PRE_NEUTRAL_MS, PSBUTTON_PRESS_MS, PSBUTTON_BETWEEN_MS,
                PSBUTTON_CROSS_MS, PSBUTTON_SECOND_PS_MS, PSBUTTON_POST_SEQUENCE_MS,
                PSBUTTON_FRAME_MS);

    send_neutral_frames(handle, PSBUTTON_PRE_NEUTRAL_MS, "pre-neutral");
    send_vdi_frames(handle, SCE_PAD_BUTTON_PS, PSBUTTON_PRESS_MS, "PS press #1");
    send_neutral_frames(handle, PSBUTTON_BETWEEN_MS, "neutral after PS #1");
    send_vdi_frames(handle, PSBUTTON_VDI_BUTTON_CROSS, PSBUTTON_CROSS_MS, "Cross press");
    send_neutral_frames(handle, PSBUTTON_BETWEEN_MS, "neutral after Cross");
    send_vdi_frames(handle, SCE_PAD_BUTTON_PS, PSBUTTON_SECOND_PS_MS, "PS press #2");
    send_neutral_frames(handle, PSBUTTON_POST_SEQUENCE_MS, "post-neutral");
#else
    notify("PSButton: pressing PS %d ms", PSBUTTON_PRESS_MS);
    klog_printf("[PSButton] sequence=SINGLE_PS pre=%dms press=%dms release=%dms frame=%dms\n",
                PSBUTTON_PRE_NEUTRAL_MS, PSBUTTON_PRESS_MS,
                PSBUTTON_RELEASE_MS, PSBUTTON_FRAME_MS);

    send_neutral_frames(handle, PSBUTTON_PRE_NEUTRAL_MS, "pre-neutral");
    send_vdi_frames(handle, SCE_PAD_BUTTON_PS, PSBUTTON_PRESS_MS, "PS press");
    send_neutral_frames(handle, PSBUTTON_RELEASE_MS, "PS release");
#endif

    /* ── Clean up only the virtual handle we created/captured. */
    if (vda_handle_owned && handle >= 0) {
        ret = scePadVirtualDeviceDeleteDevice(handle);
        klog_printf("[PSButton] virtual device deleted ret=0x%08x handle=0x%08x\n",
                    (uint32_t)ret, (uint32_t)handle);
    }

    if (klog_fd >= 0) close(klog_fd);
    notify("PSButton: done");
    psbutton_log_close();
    return 0;

fail_cleanup:
    if (vda_handle_owned && handle >= 0) {
        ret = scePadVirtualDeviceDeleteDevice(handle);
        klog_printf("[PSButton] fail-cleanup delete ret=0x%08x handle=0x%08x\n",
                    (uint32_t)ret, (uint32_t)handle);
    }
    if (klog_fd >= 0) close(klog_fd);
    psbutton_log_close();
    return 1;
}
