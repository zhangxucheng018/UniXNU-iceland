// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Platform Power Management (PSCI SYSTEM_OFF / SYSTEM_RESET)
// and shared power subsystem diagnostic logger.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <stdint.h>

extern "C" {
void opd2513_log_putc(char c) __attribute__((weak_import));
void opd2513_ufs_heartbeat_flush(const char *tag) __attribute__((weak_import));
void iceland_ufs_io_lock(void) __attribute__((weak_import));
void iceland_ufs_io_unlock(void) __attribute__((weak_import));
int native_ufs_store_sync(void) __attribute__((weak_import));
void iceland_wifi_pcie_quiesce(void) __attribute__((weak_import));

void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void iceland_cpufreq_probe(void);
void iceland_battery_probe(void);
void iceland_buttons_probe(void);
void iceland_backlight_probe(void);
void iceland_supervooc_probe(void);
void iceland_supervooc_quiesce(void) __attribute__((weak_import));
void iceland_power_probe(void);
}

namespace {
constexpr uint32_t kPsciFeatures    = 0x8400000au;
constexpr uint32_t kPsciSystemOff   = 0x84000008u;
constexpr uint32_t kPsciSystemReset = 0x84000009u;

int gOffAvail = 0;
int gResetAvail = 0;
volatile uint32_t gPowerInstalled = 0;

uint64_t psciCall(uint64_t fid, uint64_t a1) {
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "memory", "x4", "x5", "x6", "x7", "x8", "x9",
                       "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
    return x0;
}

void flushStorageBeforePowerTransition(const char *tag) {
    if (native_ufs_store_sync) {
        (void)native_ufs_store_sync();
    }
    if (opd2513_ufs_heartbeat_flush) {
        if (iceland_ufs_io_lock) iceland_ufs_io_lock();
        opd2513_ufs_heartbeat_flush(tag);
        if (iceland_ufs_io_unlock) iceland_ufs_io_unlock();
    }
}

int icelandHaltRestart(unsigned type) {
    iceland_power_log("[power] PE_halt_restart type=%u off=%d reset=%d\n",
                      type, gOffAvail, gResetAvail);
    switch (type) {
    case kPEHaltCPU:
    case kPEUPSDelayHaltCPU:
        if (!gOffAvail) return -1;
        if (iceland_supervooc_quiesce) iceland_supervooc_quiesce();
        if (iceland_wifi_pcie_quiesce) iceland_wifi_pcie_quiesce();
        flushStorageBeforePowerTransition("xnu-poweroff");
        (void)psciCall(kPsciSystemOff, 0);
        iceland_power_log("[power] PSCI SYSTEM_OFF returned unexpectedly\n");
        return -1;
    case kPERestartCPU:
    case kPEPanicRestartCPU:
    case kPEPanicRestartCPUNoCallouts:
        if (!gResetAvail) return -1;
        if (iceland_supervooc_quiesce) iceland_supervooc_quiesce();
        if (iceland_wifi_pcie_quiesce) iceland_wifi_pcie_quiesce();
        flushStorageBeforePowerTransition("xnu-restart");
        (void)psciCall(kPsciSystemReset, 0);
        iceland_power_log("[power] PSCI SYSTEM_RESET returned unexpectedly\n");
        return -1;
    case kPEPanicBegin:
        if (iceland_supervooc_quiesce) iceland_supervooc_quiesce();
        return 0;
    case kPEPanicSync:
    case kPEPagingOff:
    case kPEPanicEnd:
    case kPEPanicDiagnosticsDone:
    case kPEPanicDiagnosticsInProgress:
        return 0;
    default:
        return -1;
    }
}
}  // namespace

extern "C" {
void opd2513_log_putc(char c) __attribute__((weak_import));
char boot_progress_panic_text[2048] = {};
void boot_log_panic_flush(void);
}

extern "C" void boot_log_panic_flush(void) {
    static volatile uint32_t flushed = 0;
    if (__atomic_exchange_n(&flushed, 1u, __ATOMIC_ACQ_REL)) return;
    if (opd2513_log_putc) {
        const char *hdr = "\n[PANIC_SCREEN] ";
        for (const char *p = hdr; *p; ++p) opd2513_log_putc(*p);
        for (unsigned i = 0; i < sizeof(boot_progress_panic_text) && boot_progress_panic_text[i]; ++i) {
            opd2513_log_putc(boot_progress_panic_text[i]);
        }
        opd2513_log_putc('\n');
    }
    if (opd2513_ufs_heartbeat_flush) {
        opd2513_ufs_heartbeat_flush("xnu-panic-screen");
    }
}

extern "C" void iceland_power_log(const char *fmt, ...) {
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (opd2513_log_putc) {
        for (int i = 0; i < n && buf[i]; ++i) opd2513_log_putc(buf[i]);
    }
    IOLog("%s", buf);
}

extern "C" void iceland_power_probe(void) {
    if (!__atomic_exchange_n(&gPowerInstalled, 1u, __ATOMIC_ACQ_REL)) {
        gOffAvail = (int32_t)psciCall(kPsciFeatures, kPsciSystemOff) >= 0 ? 1 : 0;
        gResetAvail = (int32_t)psciCall(kPsciFeatures, kPsciSystemReset) >= 0 ? 1 : 0;
        int (*expected)(unsigned) = nullptr;
        bool installed = __atomic_compare_exchange_n(&PE_halt_restart, &expected,
                                                     icelandHaltRestart, false,
                                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        iceland_power_log("[power] PE_halt_restart %s (PSCI off=%d reset=%d)\n",
                          installed ? "installed" : "already-set", gOffAvail, gResetAvail);
    }
    iceland_cpufreq_probe();
    iceland_battery_probe();
    iceland_buttons_probe();
    iceland_backlight_probe();
    iceland_supervooc_probe();
}
