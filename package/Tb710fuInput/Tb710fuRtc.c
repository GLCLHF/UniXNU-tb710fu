/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PMK8550 RTC as the calendar source at boot and the sleep clock at wake.
 *
 * Read-only towards the PMIC. The RTC has its own APID, hence its own observer channel, so
 * these reads do not share registers with the key or CDC drivers; gLock serialises this file.
 * UTC = counter + offset. The offset is learned when the calendar is set (timed, date) and
 * kept in OFFSET_PATH, because this port's NVRAM is a RAM buffer.
 * tb710fu-rtc=0 disables everything here.
 */
struct nameidata; /* vnode_if.h names it in prototypes only */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <machine/atomic.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include "Tb710fuInputHardware.h"
#include "Tb710fuMem.h"
#include "Tb710fuRtcCore.h"

#define OFFSET_PATH "/private/var/db/tb710fu-rtc-offset"

/* machine_routines.h shows this only to osfmk and pexpert. */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
/* UniXNU ArmDTPlatform (e8bd8d5): board clock hook and the kernel build date less one day. */
extern void armdt_platform_clock_register(int (*read)(uint64_t *seconds), void (*set)(uint64_t seconds));
extern volatile uint64_t armdt_platform_clock_floor;

void tb710fu_rtc_start(void);
void tb710fu_rtc_data_ready(void);
void tb710fu_rtc_sleep_begin(void);
boolean_t tb710fu_rtc_sleep_end(uint64_t *ticks);

static LCK_GRP_DECLARE(gGroup, "tb710fu.rtc");
static LCK_MTX_DECLARE(gLock, &gGroup);

/* Under gLock. */
static struct tb710fu_spmi gBus;
static int gApid = -1;
static int gError = TB710FU_RTC_OFF;
static struct tb710fu_rtc_offset gOffset;
static struct tb710fu_rtc_offset gSaved;

static bool gEnabled;
static bool gDataReady;
static bool gStepping;
static thread_call_t gSaveCall;
static enum tb710fu_rtc_source gBootSource = TB710FU_RTC_FALLBACK;
static int gFileError = -1;

/* Only the power management thread touches the anchor. */
static struct tb710fu_rtc_anchor gBefore;
static bool gBeforeValid;
static struct tb710fu_sleep_result gSleep;
static uint64_t gSleepMs;

static const char *const kSource[] = {"fallback", "rtc", "offset"};
static const char *const kSleepSource[] = {"none", "timer", "rtc"};

static uint32_t rtc_read32(void *ctx, void *window, uint32_t offset)
{
    (void)ctx;
    return tb710fu_mmio_read32(window, offset);
}

static void rtc_write32(void *ctx, void *window, uint32_t offset, uint32_t value)
{
    (void)ctx;
    tb710fu_mmio_write32(window, offset, value);
}

static void rtc_barrier(void *ctx)
{
    (void)ctx;
    tb710fu_mmio_fence();
}

static int rtc_counter(uint32_t *counter)
{
    lck_mtx_assert(&gLock, LCK_MTX_ASSERT_OWNED);
    if (gApid < 0) return gError;
    gError = tb710fu_rtc_read_counter(&gBus, gApid, counter);
    return gError;
}

static enum tb710fu_rtc_source rtc_now(uint32_t *counter, uint64_t *utc, int *error)
{
    enum tb710fu_rtc_source source = TB710FU_RTC_FALLBACK;

    lck_mtx_lock(&gLock);
    *error = rtc_counter(counter);
    if (*error == 0) source = tb710fu_rtc_resolve(*counter, &gOffset, armdt_platform_clock_floor, utc);
    lck_mtx_unlock(&gLock);
    return source;
}

/* A non-zero return leaves the platform on its build-date floor. */
static int rtc_platform_read(uint64_t *seconds)
{
    uint32_t counter = 0u;
    int error = 0;

    return rtc_now(&counter, seconds, &error) == TB710FU_RTC_FALLBACK ? -1 : 0;
}

/* From clock_set_calendar_microtime() with settime_lock held: no file access here. */
static void rtc_platform_set(uint64_t seconds)
{
    uint32_t counter = 0u;
    bool save = false;

    if (os_atomic_load(&gStepping, relaxed)) return;
    lck_mtx_lock(&gLock);
    if (rtc_counter(&counter) == 0 &&
        tb710fu_rtc_learn(counter, seconds, armdt_platform_clock_floor, &gOffset))
        save = tb710fu_rtc_offset_moved(&gOffset, &gSaved);
    lck_mtx_unlock(&gLock);
    if (save && os_atomic_load(&gDataReady, acquire) && gSaveCall) thread_call_enter(gSaveCall);
}

static int rtc_file_read(struct tb710fu_rtc_offset *offset)
{
    uint8_t record[TB710FU_RTC_RECORD_BYTES + 1u];
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int resid = 0;
    int error = vnode_open(OFFSET_PATH, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);

    if (error) return error;
    if (!vnode_isreg(vp)) {
        error = EFTYPE;
    } else {
        error = vn_rdwr(UIO_READ, vp, (caddr_t)record, (int)sizeof(record), 0, UIO_SYSSPACE, IO_NOAUTH,
                        vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (!error && !tb710fu_rtc_record_unpack(record, (uint32_t)sizeof(record) - (uint32_t)resid, offset))
            error = EFTYPE;
    }
    vnode_close(vp, FREAD, ctx);
    return error;
}

/* One 32-byte write in place: a torn or foreign file fails the checksum and is ignored. */
static int rtc_file_write(const struct tb710fu_rtc_offset *offset)
{
    uint8_t record[TB710FU_RTC_RECORD_BYTES];
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int resid = 0;
    int error = vnode_open(OFFSET_PATH, O_CREAT | FWRITE | O_NOFOLLOW, 0644, 0, &vp, ctx);

    if (error) return error;
    if (!vnode_isreg(vp)) {
        error = EFTYPE;
    } else {
        struct vnode_attr va;

        tb710fu_rtc_record_pack(offset, record);
        error = vn_rdwr(UIO_WRITE, vp, (caddr_t)record, (int)sizeof(record), 0, UIO_SYSSPACE,
                        IO_NOAUTH | IO_UNIT, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (!error && resid) error = EIO;
        if (!error) {
            VATTR_INIT(&va);
            VATTR_SET(&va, va_data_size, sizeof(record));
            error = vnode_setattr(vp, &va, ctx);
        }
        if (!error) error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
    }
    const int closed = vnode_close(vp, FWRITE, ctx);
    return error ? error : closed;
}

static void rtc_save(thread_call_param_t p0, thread_call_param_t p1)
{
    struct tb710fu_rtc_offset now;

    (void)p0;
    (void)p1;
    lck_mtx_lock(&gLock);
    now = gOffset;
    lck_mtx_unlock(&gLock);
    if (!now.valid) return;

    const int error = rtc_file_write(&now);
    lck_mtx_lock(&gLock);
    gFileError = error;
    if (!error) gSaved = now;
    lck_mtx_unlock(&gLock);
    printf("TB710FU RTC: offset %lld at counter %u saved, error %d\n",
           (long long)now.offset, now.counter, error);
}

/* bsd_init, before IOKitInitializeTime(). Any failure leaves the platform clock as it was. */
void tb710fu_rtc_start(void)
{
    unsigned enable = 1u;
    uint32_t counter = 0u;
    int error = 0;

    (void)PE_parse_boot_argn("tb710fu-rtc", &enable, sizeof(enable));
    if (enable == 0u) {
        printf("TB710FU RTC: off (tb710fu-rtc=0)\n");
        return;
    }
    gEnabled = true;

    lck_mtx_lock(&gLock);
    gBus.core = (void *)ml_io_map(TB710FU_SPMI_CORE_BASE, TB710FU_SPMI_CORE_BYTES);
    gBus.obs = (void *)ml_io_map(TB710FU_SPMI_OBS_BASE, TB710FU_SPMI_OBS_BYTES);
    gBus.cnfg = (void *)ml_io_map(TB710FU_SPMI_CNFG_BASE, TB710FU_SPMI_CNFG_BYTES);
    gBus.ee = TB710FU_SPMI_EE;
    gBus.read32 = rtc_read32;
    gBus.write32 = rtc_write32;
    gBus.barrier = rtc_barrier;
    if (!gBus.core || !gBus.obs || !gBus.cnfg) {
        gError = TB710FU_RTC_NO_MAP;
    } else {
        const int found = tb710fu_spmi_find_apid(&gBus, TB710FU_RTC_PPID, &gApid);

        if (found != 0) {
            gApid = -1;
            gError = found == 3 ? TB710FU_RTC_ABSENT : TB710FU_RTC_LAYOUT;
        }
    }
    error = rtc_counter(&counter);
    lck_mtx_unlock(&gLock);

    printf("TB710FU RTC: apid %d counter %u error %d\n", gApid, counter, error);
    if (gApid < 0) return;
    gSaveCall = thread_call_allocate_with_options(rtc_save, NULL, THREAD_CALL_PRIORITY_LOW,
                                                  THREAD_CALL_OPTIONS_ONCE);
    armdt_platform_clock_register(rtc_platform_read, rtc_platform_set);
}

/* Data is mounted and launchd has not run: apply a stored offset, forwards only. */
void tb710fu_rtc_data_ready(void)
{
    struct tb710fu_rtc_offset stored = {0, 0u, 0u};
    struct tb710fu_rtc_civil c;
    uint32_t counter = 0u;
    uint64_t utc = 0u;
    clock_sec_t now = 0;
    clock_usec_t micro = 0;
    int error = 0;
    bool stepped = false;

    if (gApid < 0) return;
    const int file = rtc_file_read(&stored);
    lck_mtx_lock(&gLock);
    gFileError = file;
    if (file == 0) gOffset = gSaved = stored;
    lck_mtx_unlock(&gLock);

    const enum tb710fu_rtc_source source = rtc_now(&counter, &utc, &error);
    clock_get_calendar_microtime(&now, &micro);
    if (source != TB710FU_RTC_FALLBACK && utc > (uint64_t)now) {
        os_atomic_store(&gStepping, true, relaxed);
        clock_set_calendar_microtime((clock_sec_t)utc, 0);
        os_atomic_store(&gStepping, false, relaxed);
        clock_get_calendar_microtime(&now, &micro);
        stepped = true;
    }
    gBootSource = source;
    os_atomic_store(&gDataReady, true, release);
    tb710fu_rtc_civil((uint64_t)now, &c);
    printf("TB710FU RTC: calendar %04u-%02u-%02uT%02u:%02u:%02uZ source %s stepped %d counter %u error %d file %d\n",
           c.year, c.month, c.day, c.hour, c.minute, c.second, kSource[source], stepped ? 1 : 0,
           counter, error, file);
}

static struct tb710fu_rtc_anchor rtc_anchor(void)
{
    struct tb710fu_rtc_anchor anchor = {0u, 0u, 0u, 0u};

    lck_mtx_lock(&gLock);
    anchor.counter_valid = rtc_counter(&anchor.counter) == 0 ? 1u : 0u;
    lck_mtx_unlock(&gLock);
    anchor.base = ml_get_abstime_offset();
    anchor.abstime = mach_absolute_time();
    return anchor;
}

/* Immediately before IOPlatformExpert::sleepKernel(). */
void tb710fu_rtc_sleep_begin(void)
{
    if (!gEnabled) return;
    gBefore = rtc_anchor();
    gBeforeValid = true;
}

/* From clock_wakeup_calendar(). FALSE keeps XNU's own wake path. */
boolean_t tb710fu_rtc_sleep_end(uint64_t *ticks)
{
    uint64_t second = 0u;
    uint64_t ns = 0u;

    if (!gEnabled || !gBeforeValid) return FALSE;
    gBeforeValid = false;
    const struct tb710fu_rtc_anchor after = rtc_anchor();
    nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
    gSleep = tb710fu_rtc_sleep(&gBefore, &after, second);
    absolutetime_to_nanoseconds(gSleep.ticks, &ns);
    gSleepMs = ns / NSEC_PER_MSEC;
    printf("TB710FU RTC: slept %llu ms by %s, counter %u -> %u (valid %u/%u)\n",
           (unsigned long long)gSleepMs, kSleepSource[gSleep.source], gBefore.counter, after.counter,
           gBefore.counter_valid, after.counter_valid);
    if (gSleep.source == TB710FU_SLEEP_NONE) return FALSE;
    *ticks = gSleep.ticks;
    return TRUE;
}

enum { RTC_RAW, RTC_UTC, RTC_ERROR, RTC_SLEEP_MS };

static int rtc_number_sysctl SYSCTL_HANDLER_ARGS
{
    uint32_t counter = 0u;
    uint64_t utc = 0u;
    int error = 0;
    int64_t value = -1;

    (void)arg1;
    if (arg2 == RTC_SLEEP_MS) {
        value = (int64_t)gSleepMs;
    } else {
        const enum tb710fu_rtc_source source = rtc_now(&counter, &utc, &error);

        if (arg2 == RTC_ERROR) value = error;
        else if (arg2 == RTC_RAW && error == 0) value = (int64_t)counter;
        else if (arg2 == RTC_UTC && source != TB710FU_RTC_FALLBACK) value = (int64_t)utc;
    }
    return sysctl_handle_quad(oidp, &value, 0, req);
}

static int rtc_source_sysctl SYSCTL_HANDLER_ARGS
{
    char text[12];
    uint32_t counter = 0u;
    uint64_t utc = 0u;
    int error = 0;

    (void)arg1;
    (void)arg2;
    strlcpy(text, kSource[rtc_now(&counter, &utc, &error)], sizeof(text));
    return sysctl_handle_string(oidp, text, sizeof(text), req);
}

static int rtc_status_sysctl SYSCTL_HANDLER_ARGS
{
    char text[256];
    struct tb710fu_rtc_offset offset;
    int file;

    (void)arg1;
    (void)arg2;
    lck_mtx_lock(&gLock);
    offset = gOffset;
    file = gFileError;
    lck_mtx_unlock(&gLock);
    snprintf(text, sizeof(text),
             "boot=%s apid=%d offset=%lld offset_valid=%u learned_at=%u file=%d floor=%llu "
             "sleep=%s sleep_timer=%llu sleep_rtc=%llu",
             kSource[gBootSource], gApid, (long long)offset.offset, offset.valid, offset.counter, file,
             (unsigned long long)armdt_platform_clock_floor, kSleepSource[gSleep.source],
             (unsigned long long)gSleep.timer_ticks, (unsigned long long)gSleep.rtc_ticks);
    return sysctl_handle_string(oidp, text, sizeof(text), req);
}

#define RTC_RD (CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED)
SYSCTL_PROC(_kern, OID_AUTO, tb710fu_rtc_raw, CTLTYPE_QUAD | RTC_RD, NULL, RTC_RAW,
    rtc_number_sysctl, "Q", "PMK8550 RTC counter in seconds, -1 on error");
SYSCTL_PROC(_kern, OID_AUTO, tb710fu_rtc_utc, CTLTYPE_QUAD | RTC_RD, NULL, RTC_UTC,
    rtc_number_sysctl, "Q", "UTC derived from the RTC, -1 when unknown");
SYSCTL_PROC(_kern, OID_AUTO, tb710fu_rtc_error, CTLTYPE_QUAD | RTC_RD, NULL, RTC_ERROR,
    rtc_number_sysctl, "Q", "RTC read result (enum tb710fu_rtc_error)");
SYSCTL_PROC(_kern, OID_AUTO, tb710fu_rtc_sleep_ms, CTLTYPE_QUAD | RTC_RD, NULL, RTC_SLEEP_MS,
    rtc_number_sysctl, "Q", "Last sleep added to the calendar in milliseconds");
SYSCTL_PROC(_kern, OID_AUTO, tb710fu_rtc_source, CTLTYPE_STRING | RTC_RD, NULL, 0,
    rtc_source_sysctl, "A", "Source of tb710fu_rtc_utc: rtc, offset or fallback");
SYSCTL_PROC(_kern, OID_AUTO, tb710fu_rtc_status, CTLTYPE_STRING | RTC_RD, NULL, 0,
    rtc_status_sysctl, "A", "RTC boot source, learned offset and last sleep");
