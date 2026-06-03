/* SPDX-License-Identifier: GPL-3.0-or-later
 * psbutton.c — press PS button once via VDA/MBus, then exit.
 *
 * PS4 note:
 *   scePadVirtualDeviceAddDevice() returns a status, not a usable handle.
 *   On PS4 the usable VDI handle is the MBus DeviceId printed by klog after
 *   the VDA call. This payload opens /dev/klog before AddDevice, captures the
 *   new REMOTEPLAY/type=4/subType=2 DeviceId, binds it to the foreground user,
 *   then uses that DeviceId with scePadVirtualDeviceInsertData().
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

/* ── Button definitions ── */
#ifndef SCE_PAD_BUTTON_PS
#define SCE_PAD_BUTTON_PS      0x00010000u
#endif
#define VIRTUAL_DEVICE_TYPE_DUALSENSE 3

#define PSBUTTON_DIRECT_USER_FALLBACK 0x10000000
#define PSBUTTON_KLOG_TIMEOUT_MS      2500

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

static int is_virtual_mbus_add_line(const char *line) {
    int is_add = strstr(line, "DEVICE_ADDED") || strstr(line, "eventId=1 ADD") || strstr(line, " ADD,") || strstr(line, " ADD");
    int is_virtual = strstr(line, "REMOTEPLAY") || strstr(line, "type:4") || strstr(line, "subType:2") || strstr(line, "subType=2");
    return is_add && is_virtual;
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
    int loops = timeoutMs / 20;
    if (loops < 1) loops = 1;

    for (int l = 0; l < loops; l++) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(20000);
                continue;
            }
            klog_printf("[PSButton] klog read errno=%d\n", errno);
            return -1;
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
                if (is_virtual_mbus_add_line(line)) {
                    uint64_t id = parse_device_id_from_line(line);
                    if (id) {
                        *outDeviceId = id;
                        klog_printf("[PSButton] klog VDA candidate line: %s\n", line);
                        return 0;
                    }
                }
                line_len = 0;
                continue;
            }
            line[line_len++] = c;
        }
    }

    return -1;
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
    klog_printf("[PSButton] dlsym(sceMbusBindDeviceWithUserId)=%p\n", (void *)fn);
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

int main(void) {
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

    int32_t handle = -1;
    uint64_t deviceId = 0;
    int vda_handle_owned = 0;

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

    if (handle < 0) {
        klog_printf("[PSButton] ERROR: no VDA/MBus handle available; ret was status, not handle\n");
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

    /* ── Press PS once ──
     * Empirically confirmed on PS4 type=3/REMOTEPLAY VDA:
     *   0x00010000 = PS
     *   0x00020000 = Cross / invalid for this purpose
     * Keep the press short to avoid long-press/extra shell actions.
     */
    notify("PSButton: pressing PS");

    fill_neutral(&pad);
    ret = scePadVirtualDeviceInsertData(handle, &pad);
    klog_printf("[PSButton] pre-neutral ret=0x%08x\n", (uint32_t)ret);
    usleep(80000);

    fill_neutral(&pad);
    pad.buttons = SCE_PAD_BUTTON_PS;
    ret = scePadVirtualDeviceInsertData(handle, &pad);
    klog_printf("[PSButton] PS press mask=0x%08x ret=0x%08x\n",
                (uint32_t)SCE_PAD_BUTTON_PS, (uint32_t)ret);
    usleep(100000);

    fill_neutral(&pad);
    ret = scePadVirtualDeviceInsertData(handle, &pad);
    klog_printf("[PSButton] PS release ret=0x%08x\n", (uint32_t)ret);
    usleep(450000);

    /* ── Clean up only the virtual handle we created/captured. */
    if (vda_handle_owned && handle >= 0) {
        ret = scePadVirtualDeviceDeleteDevice(handle);
        klog_printf("[PSButton] virtual device deleted ret=0x%08x handle=0x%08x\n",
                    (uint32_t)ret, (uint32_t)handle);
    }

    if (klog_fd >= 0) close(klog_fd);
    notify("PSButton: done");
    return 0;

fail_cleanup:
    if (vda_handle_owned && handle >= 0) {
        ret = scePadVirtualDeviceDeleteDevice(handle);
        klog_printf("[PSButton] fail-cleanup delete ret=0x%08x handle=0x%08x\n",
                    (uint32_t)ret, (uint32_t)handle);
    }
    if (klog_fd >= 0) close(klog_fd);
    return 1;
}
