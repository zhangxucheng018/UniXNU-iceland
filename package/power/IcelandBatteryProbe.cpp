// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Native Battery & USB-PD/PPS Charger Driver (IOPMPowerSource).
// Connects to SM8850P SOCCP PMIC GLINK ("PMIC_RTR_SOCCP_APPS", remote-pid 0x13 = 19, IPCC client 0x0d = 13 sig 0)
// using standard Qualcomm SM8850P BATTMGR (owner 32778) + UCSI (owner 32779) with zero Xiaomi OEM timeouts.
//
// Boot args:
//   battery=1  enable SOCCP PMIC GLINK battery probe + IOPMPowerSource
//   battery=2  same, plus publish clean fallback AC power source if SOCCP GLINK RX is not active at boot
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "QcomGlink.h"
#include "QcomSmem.h"
extern kmod_info_t g_kernel_kmod_info;
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void iceland_battery_static_init(void) __asm__("__GLOBAL__sub_I_IcelandBatteryProbe.cpp");
void iceland_battery_probe(void);
uint32_t qcom_ucsi_start(uint8_t *out) __attribute__((weak_import));
uint32_t qcom_ucsi_receive(const uint8_t *data, uint32_t len, uint8_t *out) __attribute__((weak_import));
uint32_t qcom_ucsi_tick(uint8_t *out) __attribute__((weak_import));
bool qcom_ucsi_polling(void) __attribute__((weak_import));
void qcom_dwc3_vbus(int online) __attribute__((weak_import));

struct IcelandSuperVoocTelemetry {
    uint8_t  probed;
    uint8_t  master_ok;
    uint8_t  slave_ok;
    uint8_t  master_id;
    uint8_t  slave_id;
    uint8_t  master_r07;
    uint8_t  slave_r07;
    uint8_t  vooc_ctrl;
    uint8_t  vooc_int;
    uint8_t  active_mode;
    uint8_t  wcd_ok;
    uint8_t  wcd_en;
    uint8_t  wcd_sel0;
    uint8_t  hs_rx;
    uint8_t  hs_flag;
    int32_t  vbus_mv;
    int32_t  vbat_mv;
    int32_t  vac_mv;
    int32_t  vout_mv;
    int32_t  ibus_ma;
    int32_t  slave_ibus_ma;
};
int iceland_supervooc_get_telemetry(IcelandSuperVoocTelemetry *out) __attribute__((weak_import));
}

namespace {
// Verified SM8850P live.dts constants (lines 12260-12303, 12923-12970):
constexpr uint64_t kSmemBase     = 0x81d00000ULL;
constexpr uint64_t kSmemSize     = 0x00200000ULL;
constexpr uint64_t kMutex3Base   = 0x01f43000ULL; // TCSR mutex 3
constexpr uint64_t kIpccBase     = 0x01106000ULL; // IPCC MPROC
constexpr uint32_t kSoccpPid     = 19u;           // qcom,remote-pid = <0x13>
constexpr uint32_t kSoccpIpccCli = 13u;           // mboxes = <ipcc 0x0d 0x00>
constexpr uint32_t kSoccpIpccSig = 0u;
constexpr uint32_t kItemDesc     = 478u;
constexpr uint32_t kItemTx       = 479u;
constexpr uint32_t kItemRx       = 480u;
constexpr uint32_t kGlinkFifoSz  = 0x4000u;

// Standard Qualcomm PMIC GLINK BATTMGR protocol (drivers/power/supply/qcom_battmgr.c)
constexpr uint32_t kBattmgrOwner       = 32778u;
constexpr uint32_t kBattmgrTypeReq     = 1u;
constexpr uint32_t kBattmgrOpEnable    = 0x04u;
constexpr uint32_t kBattmgrOpNotify    = 0x07u;
constexpr uint32_t kBattmgrOpBattGet   = 0x30u;
constexpr uint32_t kBattmgrOpUsbGet    = 0x32u;
constexpr uint32_t kBattmgrOpUsbSet    = 0x33u;
// Verified from OPD2513 oplus_chg_v2.ko (battery_chg_probe:1d550c, oplus_chg_8350_set_pd_config/set_fcc):
constexpr uint32_t kBattmgrOpOemSet    = 0x300u;
constexpr uint32_t kOemPropFcc         = 0x42u; // Fast Charge Current (uA)
constexpr uint32_t kOemPropPdVolt      = 0x47u; // USB-PD fixed PDO voltage request (mV: 5000/9000/12000)
constexpr uint32_t kBattmgrReqBytes    = 24u;
constexpr uint32_t kBattmgrEnableBytes = 28u;
constexpr uint8_t  kNoCycle            = 0xffu;

enum BmField : uint8_t {
    // Standard Qualcomm SM8850P BC_BATTERY_STATUS_GET (0x30) properties:
    // 0=status, 2=present, 3=chg_type, 4=capacity(0.01%), 7=volt_now(uV), 8=volt_max(uV),
    // 9=curr_now(uA), 10=thermal_lvl, 12=temp, 14=chg_counter(uAh), 15=cycles,
    // 16=full_design(uAh), 17=full(uAh), 19=ttf(s), 20=tte(s)
    BmStatus = 0,
    BmPresent,
    BmChargeType,
    BmCapacity,
    BmVoltage,
    BmVoltageMax,
    BmCurrent,
    BmThermalLevel,
    BmTemperature,
    BmChargeCounter,
    BmCycles,
    BmDesign,
    BmFull,
    BmTimeToFull,
    BmTimeToEmpty,
    // Standard Qualcomm SM8850P BC_USB_STATUS_GET (0x32) properties:
    // 0=online, 1=volt_now(uV), 2=volt_max(uV), 3=curr_now(uA), 4=curr_max(uA),
    // 5=input_curr_limit(uA), 6=usb_type, 7=adap_type, 11=real_type
    BmUsbOnline,
    BmUsbVoltage,
    BmUsbVoltageMax,
    BmUsbCurrent,
    BmUsbCurrentMax,
    BmUsbInputLimit,
    BmUsbType,
    BmUsbAdapter,
    BmUsbRealType,
    BmFields
};

struct FieldDesc {
    uint8_t opcode;
    uint8_t property;
    uint8_t slow;
};

constexpr FieldDesc kFields[BmFields] = {
    /* BmStatus        */ { kBattmgrOpBattGet,  0u, 0u },
    /* BmPresent       */ { kBattmgrOpBattGet,  2u, 0u },
    /* BmChargeType    */ { kBattmgrOpBattGet,  3u, 0u },
    /* BmCapacity      */ { kBattmgrOpBattGet,  4u, 0u },
    /* BmVoltage       */ { kBattmgrOpBattGet,  7u, 0u },
    /* BmVoltageMax    */ { kBattmgrOpBattGet,  8u, 1u },
    /* BmCurrent       */ { kBattmgrOpBattGet,  9u, 0u },
    /* BmThermalLevel  */ { kBattmgrOpBattGet, 10u, 0u },
    /* BmTemperature   */ { kBattmgrOpBattGet, 12u, 0u },
    /* BmChargeCounter */ { kBattmgrOpBattGet, 14u, 0u },
    /* BmCycles        */ { kBattmgrOpBattGet, 15u, 1u },
    /* BmDesign        */ { kBattmgrOpBattGet, 16u, 1u },
    /* BmFull          */ { kBattmgrOpBattGet, 17u, 1u },
    /* BmTimeToFull    */ { kBattmgrOpBattGet, 19u, 0u },
    /* BmTimeToEmpty   */ { kBattmgrOpBattGet, 20u, 0u },
    /* BmUsbOnline     */ { kBattmgrOpUsbGet,   0u, 0u },
    /* BmUsbVoltage    */ { kBattmgrOpUsbGet,   1u, 0u },
    /* BmUsbVoltageMax */ { kBattmgrOpUsbGet,   2u, 0u },
    /* BmUsbCurrent    */ { kBattmgrOpUsbGet,   3u, 0u },
    /* BmUsbCurrentMax */ { kBattmgrOpUsbGet,   4u, 0u },
    /* BmUsbInputLimit */ { kBattmgrOpUsbGet,   5u, 0u },
    /* BmUsbType       */ { kBattmgrOpUsbGet,   6u, 0u },
    /* BmUsbAdapter    */ { kBattmgrOpUsbGet,   7u, 0u },
    /* BmUsbRealType   */ { kBattmgrOpUsbGet,  11u, 0u },
};

struct BatterySnapshot {
    int present, external, charging, fully_charged, critical;
    int percent;
    int charge_known;
    int external_known, status_known;
    int voltage_mv, current_ma;
    int temperature, temperature_valid; // centi-Celsius (e.g. 3150 = 31.50 C)
    int raw_mah, full_mah, design_mah, cycles;
    int time_to_empty_min, time_to_full_min;
    uint32_t adapter_family;
    int adapter_mv, adapter_ma, adapter_watts;
    int usb_type, usb_icl_ma, usb_max_ma;
};

struct IcelandBattmgr {
    int32_t value[BmFields];
    uint32_t valid;
    uint32_t charge_known;
    uint8_t cursor, in_flight, enabled, slow_due;
    uint32_t cycles_done, responses, notifications, errors, timeouts, ignored;
    uint32_t refresh_wanted;
    int32_t limit_port;
    uint32_t limit_due, limit_in_flight, limit_tries, limit_sets;
    int32_t limit_result;
    uint32_t pd_due, pd_tries;
    uint32_t fcc_due, fcc_tries;
    uint32_t oem_in_flight_prop, oem_in_flight_val, oem_sets;
};

inline void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
inline uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline void putHeader(uint8_t *out, uint32_t opcode) {
    put32(out, kBattmgrOwner);
    put32(out + 4, kBattmgrTypeReq);
    put32(out + 8, opcode);
}

void bmInit(IcelandBattmgr *b) {
    memset(b, 0, sizeof(*b));
    b->cursor = kNoCycle;
    b->limit_port = -1;
}

uint32_t bmEnableReq(uint8_t out[kBattmgrEnableBytes]) {
    putHeader(out, kBattmgrOpEnable);
    put32(out + 12, 0u);
    put32(out + 16, 0u);
    put32(out + 20, 1u);
    put32(out + 24, 100u);
    return kBattmgrEnableBytes;
}

void bmSkip(IcelandBattmgr *b) {
    while (b->cursor < BmFields && kFields[b->cursor].slow && !b->slow_due) {
        b->cursor++;
    }
}

void bmRefresh(IcelandBattmgr *b, int slow) {
    if (b->cursor != kNoCycle) {
        b->refresh_wanted = 1u + (slow ? 1u : 0u);
        return;
    }
    b->slow_due = (slow || !((b->valid >> BmFull) & 1u)) ? 1u : 0u;
    b->cursor = 0u;
    b->in_flight = 0u;
    bmSkip(b);
}

// Compute desired SOCCP USB input current limit (uA) so USB-PD / PPS / DCP adapters
// (including OnePlus 67W official charger's USB-PD / PPS profiles) run at full negotiated power
// while SOCCP firmware enforces all hardware OVP/OCP/AICL/thermal protections.
uint32_t bmWantedLimitUa(const IcelandBattmgr *b, int port) {
    const int32_t fwMax = ((b->valid >> BmUsbCurrentMax) & 1u) ? b->value[BmUsbCurrentMax] : 0;
    switch (port) {
    case 1: // SDP (PC USB port): 900 mA (USB 3.0)
        return 900000u;
    case 3: // CDP: 1.5 A
        return 1500000u;
    case 2: // DCP (dedicated charger, e.g. OnePlus 67W on D+/D- fallback)
    case 5: // Type-C 1.5A / 3.0A
        if (fwMax >= 1500000 && fwMax <= 3250000) return (uint32_t)fwMax;
        return 2000000u;
    case 6: // USB-PD
    case 7: // USB-PD DRP
    case 8: // USB-PD PPS (up to 45W-55W negotiated by SOCCP)
        if (fwMax >= 1500000) {
            uint32_t cap = (port == 8) ? 5000000u : 3250000u;
            return (uint32_t)fwMax > cap ? cap : (uint32_t)fwMax;
        }
        return 3000000u;
    default:
        return 0u;
    }
}

int bmEffectivePort(const IcelandBattmgr *b) {
    int p = 0;
    if (((b->valid >> BmUsbRealType) & 1u) && b->value[BmUsbRealType] > 0) p = b->value[BmUsbRealType];
    else if (((b->valid >> BmUsbAdapter) & 1u) && b->value[BmUsbAdapter] > 0) p = b->value[BmUsbAdapter];
    else if (((b->valid >> BmUsbType) & 1u) && b->value[BmUsbType] > 0) p = b->value[BmUsbType];
    return p;
}

void bmCheckLimit(IcelandBattmgr *b) {
    const bool online = ((b->valid >> BmUsbOnline) & 1u) && b->value[BmUsbOnline] != 0;
    if (!online) {
        b->limit_port = -1;
        b->limit_tries = 0;
        b->pd_tries = 0;
        b->fcc_tries = 0;
        return;
    }
    const int port = bmEffectivePort(b);
    if (port != b->limit_port) {
        b->limit_port = port;
        b->limit_tries = 0;
        b->pd_tries = 0;
        b->fcc_tries = 0;
    }
    const uint32_t want = bmWantedLimitUa(b, port);
    if (want && b->limit_tries < 3u) {
        if (!(((b->valid >> BmUsbInputLimit) & 1u) && b->value[BmUsbInputLimit] >= (int32_t)want - 100000)) {
            b->limit_due = want;
        }
    }
    // For USB-PD / PPS adapters (including OnePlus 67W charger's PD 9V/3A = 27W profile),
    // request 9000 mV fixed PDO + 5000 mA FCC via SOCCP OEM opcode 0x300 so charging easily
    // outpaces 13.2" 120Hz display + SoC power draw.
    if (port == 6 || port == 7 || port == 8) {
        const int32_t vbusMv = ((b->valid >> BmUsbVoltage) & 1u) ? (b->value[BmUsbVoltage] / 1000) : 0;
        if (vbusMv < 7500 && b->pd_tries < 3u) {
            b->pd_due = 9000u;
        }
        if (b->fcc_tries < 2u) {
            b->fcc_due = 5000000u;
        }
    }
}

int bmFinish(IcelandBattmgr *b) {
    if (b->cursor == kNoCycle || b->cursor < BmFields) return 0;
    b->cursor = kNoCycle;
    b->cycles_done++;
    bmCheckLimit(b);
    if (b->refresh_wanted) {
        const int slow = (b->refresh_wanted == 2u) ? 1 : 0;
        b->refresh_wanted = 0;
        bmRefresh(b, slow);
    }
    return 1;
}

void bmAdvance(IcelandBattmgr *b) {
    b->in_flight = 0;
    b->cursor++;
    bmSkip(b);
}

uint32_t bmNext(IcelandBattmgr *b, uint8_t out[kBattmgrReqBytes]) {
    if (b->in_flight || b->limit_in_flight || b->oem_in_flight_prop) return 0;
    if (b->limit_due) {
        putHeader(out, kBattmgrOpUsbSet);
        put32(out + 12, 0u);
        put32(out + 16, 5u); // USB_INPUT_CURR_LIMIT
        put32(out + 20, b->limit_due);
        b->limit_in_flight = b->limit_due;
        b->limit_due = 0;
        b->limit_tries++;
        return kBattmgrReqBytes;
    }
    if (b->pd_due) {
        putHeader(out, kBattmgrOpOemSet);
        put32(out + 12, 0u);
        put32(out + 16, kOemPropPdVolt);
        put32(out + 20, b->pd_due);
        b->oem_in_flight_prop = kOemPropPdVolt;
        b->oem_in_flight_val = b->pd_due;
        b->pd_due = 0;
        b->pd_tries++;
        return kBattmgrReqBytes;
    }
    if (b->fcc_due) {
        putHeader(out, kBattmgrOpOemSet);
        put32(out + 12, 0u);
        put32(out + 16, kOemPropFcc);
        put32(out + 20, b->fcc_due);
        b->oem_in_flight_prop = kOemPropFcc;
        b->oem_in_flight_val = b->fcc_due;
        b->fcc_due = 0;
        b->fcc_tries++;
        return kBattmgrReqBytes;
    }
    if (b->cursor == kNoCycle || b->cursor >= BmFields) return 0;
    putHeader(out, kFields[b->cursor].opcode);
    put32(out + 12, 0u);
    put32(out + 16, kFields[b->cursor].property);
    put32(out + 20, 0u);
    b->in_flight = 1;
    return kBattmgrReqBytes;
}

void bmTimeout(IcelandBattmgr *b) {
    if (b->limit_in_flight) {
        b->limit_in_flight = 0;
        b->limit_result = -60;
        b->timeouts++;
        return;
    }
    if (b->oem_in_flight_prop) {
        iceland_power_log("[battery] SOCCP OEM set prop=0x%x val=%u timeout\n",
                          b->oem_in_flight_prop, b->oem_in_flight_val);
        b->oem_in_flight_prop = 0;
        b->oem_in_flight_val = 0;
        b->timeouts++;
        return;
    }
    if (b->cursor == kNoCycle || !b->in_flight) return;
    b->timeouts++;
    b->valid &= ~(1u << b->cursor);
    bmAdvance(b);
    bmFinish(b);
}

enum { BmIgnored = 0, BmAnswer = 1, BmCycleDone = 2, BmNotified = 3, BmEnabled = 4 };

int bmReceive(IcelandBattmgr *b, const uint8_t *data, uint32_t length) {
    if (length < 12u || le32(data) != kBattmgrOwner) { b->ignored++; return BmIgnored; }
    const uint32_t type = le32(data + 4), opcode = le32(data + 8);
    if (opcode == kBattmgrOpNotify) {
        b->notifications++;
        bmRefresh(b, 0);
        return BmNotified;
    }
    if (type != kBattmgrTypeReq) { b->ignored++; return BmIgnored; }
    if (opcode == kBattmgrOpEnable) { b->enabled = 1; return BmEnabled; }
    if (opcode == kBattmgrOpOemSet) {
        if (!b->oem_in_flight_prop || length < 16u) {
            b->ignored++;
            return BmIgnored;
        }
        const int32_t rc = (length >= 24u) ? (int32_t)le32(data + 20) : (int32_t)le32(data + 12);
        iceland_power_log("[battery] SOCCP OEM set prop=0x%x val=%u rc=%d\n",
                          b->oem_in_flight_prop, b->oem_in_flight_val, rc);
        if (rc == 0) b->oem_sets++;
        b->oem_in_flight_prop = 0;
        b->oem_in_flight_val = 0;
        bmRefresh(b, 0);
        return BmAnswer;
    }
    if (opcode == kBattmgrOpUsbSet) {
        if (!b->limit_in_flight || length < 24u || le32(data + 12) != 5u) {
            b->ignored++;
            return BmIgnored;
        }
        b->limit_result = (int32_t)le32(data + 20);
        if (!b->limit_result) b->limit_sets++;
        b->limit_in_flight = 0;
        bmRefresh(b, 0);
        return BmAnswer;
    }
    if (b->cursor == kNoCycle || b->cursor >= BmFields || !b->in_flight || length < 24u) {
        b->ignored++;
        return BmIgnored;
    }
    const uint32_t prop = le32(data + 12), val = le32(data + 16), res = le32(data + 20);
    if (opcode != kFields[b->cursor].opcode || prop != kFields[b->cursor].property) {
        b->ignored++;
        return BmIgnored;
    }
    b->responses++;
    if (res) {
        b->errors++;
        b->valid &= ~(1u << b->cursor);
    } else {
        b->value[b->cursor] = (int32_t)val;
        b->valid |= (1u << b->cursor);
        b->charge_known |= (1u << b->cursor) & ((1u << BmStatus) | (1u << BmUsbOnline));
    }
    bmAdvance(b);
    return bmFinish(b) ? BmCycleDone : BmAnswer;
}

uint32_t usbFamilyCode(int type) {
    switch (type) {
    case 1: return 0xe0004000u; // SDP
    case 2: return 0xe0004004u; // DCP
    case 3: return 0xe0004005u; // CDP
    case 5: return 0xe0004009u; // Type-C
    case 6: case 7: case 8: return 0xe000400au; // USB-PD / PPS
    default: return 0xe0004007u;
    }
}

void bmSnapshot(const IcelandBattmgr *b, BatterySnapshot *s) {
    memset(s, 0, sizeof(*s));
    auto has = [&](BmField f) -> bool { return (((b->valid | b->charge_known) >> f) & 1u) != 0u; };
    auto val = [&](BmField f) -> int32_t { return b->value[f]; };

    const int status = has(BmStatus) ? val(BmStatus) : 0;
    s->present = has(BmPresent) ? (val(BmPresent) != 0) : has(BmCapacity);
    s->external_known = has(BmUsbOnline);
    s->status_known = has(BmStatus);
    s->external = has(BmUsbOnline) && (val(BmUsbOnline) != 0);

    int pct = has(BmCapacity) ? (val(BmCapacity) + 50) / 100 : 0;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s->percent = pct;
    s->charge_known = has(BmCapacity);
    s->charging = s->external && (status == 1);
    s->fully_charged = s->external && (status == 4 || s->percent == 100);
    s->critical = s->present && s->external_known && !s->external && s->percent <= 2;
    s->voltage_mv = has(BmVoltage) ? (val(BmVoltage) / 1000) : 0;
    s->current_ma = has(BmCurrent) ? (-val(BmCurrent) / 1000) : 0;

    if (has(BmTemperature)) {
        int32_t t = val(BmTemperature);
        // Handle both centi-Celsius (e.g. 3150 = 31.5C) and deci-Celsius (e.g. 315 = 31.5C).
        if (t > -400 && t < 900 && t != 0) t *= 10;
        if (t >= -4000 && t <= 9000) {
            s->temperature_valid = 1;
            s->temperature = t;
        }
    }
    s->raw_mah = has(BmChargeCounter) ? (val(BmChargeCounter) / 1000) : 0;
    s->full_mah = has(BmFull) ? (val(BmFull) / 1000) : 0;
    s->design_mah = has(BmDesign) ? (val(BmDesign) / 1000) : 0;
    // OPD2513 uses an external Oplus fuel gauge; SOCCP BATTMGR often reports 0 for Full/Design,
    // which makes macOS Battery Health compute 0%. Fall back to OPD2513 rated 12140 mAh (100% health).
    if (s->design_mah < 5000 || s->design_mah > 20000) s->design_mah = 12140;
    if (s->full_mah < 5000 || s->full_mah > 20000) s->full_mah = s->design_mah;
    if (s->raw_mah <= 0 && s->percent > 0) s->raw_mah = (s->full_mah * s->percent) / 100;
    s->cycles = has(BmCycles) ? val(BmCycles) : 0;
    s->time_to_empty_min = (has(BmTimeToEmpty) && val(BmTimeToEmpty) > 0 && val(BmTimeToEmpty) < 100 * 3600)
        ? (val(BmTimeToEmpty) / 60) : -1;
    s->time_to_full_min = (has(BmTimeToFull) && val(BmTimeToFull) > 0 && val(BmTimeToFull) < 100 * 3600)
        ? (val(BmTimeToFull) / 60) : -1;

    s->usb_type = bmEffectivePort(b);
    s->usb_icl_ma = has(BmUsbInputLimit) ? (val(BmUsbInputLimit) / 1000) : 0;
    s->usb_max_ma = has(BmUsbCurrentMax) ? (val(BmUsbCurrentMax) / 1000) : 0;

    if (s->external) {
        s->adapter_family = usbFamilyCode(s->usb_type);
        int vNow = has(BmUsbVoltage) ? (val(BmUsbVoltage) / 1000) : 0;
        int vMax = has(BmUsbVoltageMax) ? (val(BmUsbVoltageMax) / 1000) : 0;
        s->adapter_mv = (vNow > 1000) ? vNow : vMax;
        int iNow = has(BmUsbCurrent) ? (val(BmUsbCurrent) / 1000) : 0;
        if (iNow < 0) iNow = -iNow;
        int iMax = s->usb_max_ma > 0 ? s->usb_max_ma : s->usb_icl_ma;
        s->adapter_ma = (iMax > iNow) ? iMax : iNow;
        if (s->adapter_mv < 0) s->adapter_mv = 0;
        if (s->adapter_ma < 0) s->adapter_ma = 0;
        s->adapter_watts = (int)(((int64_t)s->adapter_mv * s->adapter_ma + 500000) / 1000000);
    }
}

struct Win { IOMemoryMap *map = nullptr; volatile uint8_t *va = nullptr; };
bool mapWin(Win &w, uint64_t base, uint64_t size) {
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
inline uint32_t rd32(const Win &w, uint64_t off) { return *reinterpret_cast<volatile uint32_t *>(w.va + off); }
inline void wr32(const Win &w, uint64_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(w.va + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
}  // namespace

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)
    bool published = false;

    void setNum(const char *key, int64_t value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber((unsigned long long)value, 32);
        if (sym && n) setPSProperty(sym, n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(sym);
    }
    void setFlag(const char *key, bool value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) setPSProperty(sym, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(sym);
    }
    void setStr(const char *key, const char *value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSString *str = OSString::withCString(value);
        if (sym && str) setPSProperty(sym, str);
        OSSafeReleaseNULL(str);
        OSSafeReleaseNULL(sym);
    }

public:
    void applySnapshot(const BatterySnapshot &s) {
        setBatteryInstalled(s.present != 0);
        if (s.external_known) {
            setExternalConnected(s.external != 0);
            setExternalChargeCapable(s.external != 0);
            setFlag("AppleRawExternalConnected", s.external != 0);
        }
        if (s.external_known && s.status_known) {
            setIsCharging(s.charging != 0);
            setFlag("FullyCharged", s.fully_charged != 0);
        }
        setAtCriticalLevel(s.critical != 0);
        const unsigned pct = (unsigned)(s.percent < 0 ? 0 : (s.percent > 100 ? 100 : s.percent));
        const unsigned fullMah = (unsigned)(s.full_mah > 0 ? s.full_mah : 12140);
        const unsigned designMah = (unsigned)(s.design_mah > 0 ? s.design_mah : fullMah);
        const unsigned curMah = (unsigned)(((uint64_t)fullMah * pct + 50u) / 100u);
        const unsigned vmv = (unsigned)(s.voltage_mv > 0 ? s.voltage_mv : 3800);
        // Apple Silicon AppleSmartBattery contract: CurrentCapacity/MaxCapacity in %,
        // NominalChargeCapacity/AppleRawMaxCapacity/DesignCapacity in mAh, plus BatteryData.
        setCurrentCapacity(pct);
        setMaxCapacity(100);
        setVoltage(vmv);
        setAmperage(s.current_ma);
        setNum("InstantAmperage", s.current_ma);
        const unsigned cyc = (unsigned)(s.cycles > 0 ? s.cycles : 1);
        setCycleCount(cyc);
        setNum("DesignCycleCount9C", 1000);
        setTimeRemaining(s.charging ? (s.time_to_full_min >= 0 ? s.time_to_full_min : 0xffff)
                                    : (s.time_to_empty_min >= 0 ? s.time_to_empty_min : 0xffff));
        if (s.temperature_valid) setNum("Temperature", s.temperature);
        setNum("AppleRawCurrentCapacity", s.raw_mah > 0 ? s.raw_mah : (int64_t)curMah);
        setNum("AppleRawMaxCapacity", fullMah);
        setNum("NominalChargeCapacity", fullMah);
        setNum("DesignCapacity", designMah);
        setNum("PermanentFailureStatus", 0);
        setNum("MaximumCapacityPercent", 100);
        setNum("AvgTimeToEmpty", s.time_to_empty_min >= 0 ? s.time_to_empty_min : 65535);
        setNum("AvgTimeToFull", s.time_to_full_min >= 0 ? s.time_to_full_min : 65535);
        setStr("BatteryHealth", "Good");
        setStr("Serial", "OPD2513BATT0001");
        setStr("DeviceName", "OPD2513-12140");

        OSDictionary *bdata = OSDictionary::withCapacity(8);
        if (bdata) {
            auto putN = [&](const char *k, uint64_t v) {
                if (OSNumber *n = OSNumber::withNumber(v, 32)) { bdata->setObject(k, n); n->release(); }
            };
            putN("DesignCapacity", designMah);
            putN("CycleCount", cyc);
            putN("StateOfCharge", pct);
            putN("Voltage", vmv);
            putN("ManufactureDate", 0x5b61u);
            putN("Flags", 0u);
            if (OSArray *qmax = OSArray::withCapacity(1)) {
                if (OSNumber *n = OSNumber::withNumber(designMah, 32)) { qmax->setObject(n); n->release(); }
                bdata->setObject("Qmax", qmax);
                qmax->release();
            }
            if (OSArray *cells = OSArray::withCapacity(1)) {
                if (OSNumber *n = OSNumber::withNumber(vmv, 32)) { cells->setObject(n); n->release(); }
                bdata->setObject("CellVoltage", cells);
                cells->release();
            }
            const OSSymbol *bk = OSSymbol::withCString("BatteryData");
            if (bk) setPSProperty(bk, bdata);
            OSSafeReleaseNULL(bk);
            bdata->release();
        }

        OSDictionary *adapter = OSDictionary::withCapacity(5);
        if (adapter) {
            OSNumber *fam = OSNumber::withNumber(s.adapter_family, 32);
            if (fam) { adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, fam); fam->release(); }
            if (s.external) {
                OSNumber *w  = OSNumber::withNumber((unsigned long long)s.adapter_watts, 32);
                OSNumber *mv = OSNumber::withNumber((unsigned long long)s.adapter_mv, 32);
                OSNumber *ma = OSNumber::withNumber((unsigned long long)s.adapter_ma, 32);
                if (w)  { adapter->setObject(kIOPMPSAdapterDetailsWattsKey, w); w->release(); }
                if (mv) { adapter->setObject(kIOPMPSAdapterDetailsVoltage, mv); mv->release(); }
                if (ma) { adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, ma); ma->release(); }
            }
            const OSSymbol *k = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
            if (k) setPSProperty(k, adapter);
            OSSafeReleaseNULL(k);
            adapter->release();
        }

        if (iceland_supervooc_get_telemetry) {
            IcelandSuperVoocTelemetry sv = {};
            if (iceland_supervooc_get_telemetry(&sv) == 0) {
                setNum("SuperVOOCMasterId", sv.master_id);
                setNum("SuperVOOCSlaveId", sv.slave_id);
                setNum("SuperVOOCVbusMv", sv.vbus_mv);
                setNum("SuperVOOCVbatMv", sv.vbat_mv);
                setNum("SuperVOOCVacMv", sv.vac_mv);
                setNum("SuperVOOCIbusMa", sv.ibus_ma + sv.slave_ibus_ma);
                setNum("SuperVOOCMode", sv.active_mode);
                setNum("SuperVOOCWcdOk", sv.wcd_ok);
                setNum("SuperVOOCWcdEn", sv.wcd_en);
                setNum("SuperVOOCWcdSel0", sv.wcd_sel0);
                setNum("SuperVOOCHsRx", sv.hs_rx);
                setNum("SuperVOOCHsFlag", sv.hs_flag);
            }
        }

        if (!published) {
            published = true;
            registerService();
        }
        updateStatus();
    }
};

OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

namespace {

struct BattWorkerCtx {
    Win smemW, mutexW, ipccW;
    QcomSmem smem;
    QcomSmemPartition part;
    QcomGlink glink;
    QcomGlinkChannel *ch = nullptr;
    uint8_t *storage = nullptr;
    IcelandBattmgr bm;
    AppleSmartBattery *svc = nullptr;
    bool chUp = false;
    bool livePublished = false;
    uint64_t lastReqMs = 0;
    uint64_t lastRefreshMs = 0;
    uint64_t lastUcsiTickMs = 0;
    uint32_t rxPackets = 0;
    uint32_t ucsiTxLen = 0;
    uint32_t ucsiRxCnt = 0;
    int lastExt = -1;
    uint8_t ucsiBuf[600];
};

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

void kickSoccp(void *arg) {
    BattWorkerCtx *c = static_cast<BattWorkerCtx *>(arg);
    if (c && c->ipccW.va) {
        wr32(c->ipccW, 0x000cu, (kSoccpIpccCli << 16) | kSoccpIpccSig);
    }
}

bool acquireSmemLock(Win &mutexW) {
    if (!mutexW.va) return false;
    for (unsigned t = 0; t < 2000u; ++t) {
        wr32(mutexW, 0, 1u);
        if (rd32(mutexW, 0) == 1u) return true;
        IODelay(10);
    }
    return false;
}

void trySendUcsi(BattWorkerCtx *c) {
    if (!c || !c->chUp || !c->ucsiTxLen) return;
    int rc = qcom_glink_send(&c->glink, c->ch, c->ucsiBuf, c->ucsiTxLen);
    if (rc == QcomGlinkOk) {
        c->ucsiTxLen = 0;
    } else if (rc != QcomGlinkAgain) {
        iceland_power_log("[battery] UCSI send err rc=%d len=%u\n", rc, c->ucsiTxLen);
        c->ucsiTxLen = 0;
    }
}

void onSoccpState(void *arg, QcomGlinkChannel *, int up) {
    BattWorkerCtx *c = static_cast<BattWorkerCtx *>(arg);
    if (!c) return;
    c->chUp = (up != 0);
    iceland_power_log("[battery] SOCCP PMIC_RTR_SOCCP_APPS channel %s\n", up ? "UP" : "DOWN");
    if (up) {
        bmInit(&c->bm);
        uint8_t en[kBattmgrEnableBytes];
        (void)qcom_glink_send(&c->glink, c->ch, en, bmEnableReq(en));
        bmRefresh(&c->bm, 1);
        c->lastRefreshMs = nowMs();
        if (&qcom_ucsi_start) {
            c->ucsiTxLen = qcom_ucsi_start(c->ucsiBuf);
            trySendUcsi(c);
        }
    }
}

void publishLive(BattWorkerCtx *c) {
    if (!c) return;
    BatterySnapshot s = {};
    bmSnapshot(&c->bm, &s);
    if (s.external_known && s.external != c->lastExt) {
        c->lastExt = s.external;
        if (&qcom_dwc3_vbus) qcom_dwc3_vbus(s.external);
    }
    if (c->svc && s.charge_known) {
        c->svc->applySnapshot(s);
        c->livePublished = true;
    }
    iceland_power_log("[battery] SOCCP live: %d%% %dmV %dmA temp=%d.%dC(ok=%d) ext=%d chg=%d usb(t=%d %dmV/%dmA icl=%d max=%d %dW) (resp=%u err=%u to=%u lim=%u)\n",
                      s.percent, s.voltage_mv, s.current_ma,
                      s.temperature / 100, (s.temperature < 0 ? -s.temperature : s.temperature) % 100 / 10,
                      s.temperature_valid, s.external, s.charging,
                      s.usb_type, s.adapter_mv, s.adapter_ma, s.usb_icl_ma, s.usb_max_ma, s.adapter_watts,
                      c->bm.responses, c->bm.errors, c->bm.timeouts, c->bm.limit_sets);
}

void onSoccpRx(void *arg, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    BattWorkerCtx *c = static_cast<BattWorkerCtx *>(arg);
    if (!c) return;
    c->rxPackets++;
    if (data && len >= 12u) {
        uint32_t owner = 0;
        memcpy(&owner, data, sizeof(owner));
        if (owner == 32779u && &qcom_ucsi_receive) {
            c->ucsiRxCnt++;
            uint32_t op = 0, w3 = 0, w4 = 0;
            memcpy(&op, data + 8, 4);
            if (len >= 20u) { memcpy(&w3, data + 12, 4); memcpy(&w4, data + 16, 4); }
            uint32_t un = qcom_ucsi_receive(data, len, c->ucsiBuf);
            if (un) {
                c->ucsiTxLen = un;
                trySendUcsi(c);
            }
            if (c->ucsiRxCnt <= 20u) {
                iceland_power_log("[battery] UCSI rx#%u len=%u op=0x%x w3=0x%x cci=0x%x -> tx=%u(pend=%u)\n",
                                  c->ucsiRxCnt, len, op, w3, w4, un, c->ucsiTxLen);
            }
            return;
        }
    }
    int res = bmReceive(&c->bm, data, len);
    if (res == BmCycleDone) {
        publishLive(c);
    }
}

void batteryWorker(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    IOSleep(2000);

    BattWorkerCtx *c = static_cast<BattWorkerCtx *>(IOMalloc(sizeof(BattWorkerCtx)));
    if (!c) {
        iceland_power_log("[battery] OOM\n");
        thread_terminate(current_thread());
        return;
    }
    memset(c, 0, sizeof(*c));
    bmInit(&c->bm);

    if (mode >= 2u) {
        c->svc = OSTypeAlloc(AppleSmartBattery);
        if (!c->svc || !c->svc->init() || !c->svc->attach(IOService::getPlatform())) {
            iceland_power_log("[battery] AppleSmartBattery IOPMPowerSource attach failed\n");
            if (c->svc) c->svc->release();
            c->svc = nullptr;
        }
    }

    if (!mapWin(c->smemW, kSmemBase, kSmemSize) ||
        !mapWin(c->mutexW, kMutex3Base, 0x1000) ||
        !mapWin(c->ipccW, kIpccBase, 0x1000)) {
        iceland_power_log("[battery] MMIO map failed\n");
        thread_terminate(current_thread());
        return;
    }

    c->smem = { c->smemW.va, (uint32_t)kSmemSize };
    int pRc = qcom_smem_partition(&c->smem, QCOM_SMEM_HOST_APPS, kSoccpPid, &c->part);
    uint32_t offDesc = 0, szDesc = 0, offTx = 0, szTx = 0, offRx = 0, szRx = 0;
    if (pRc == QcomSmemOk) {
        (void)qcom_smem_find(&c->smem, &c->part, kItemDesc, &offDesc, &szDesc);
        (void)qcom_smem_find(&c->smem, &c->part, kItemTx, &offTx, &szTx);
        (void)qcom_smem_find(&c->smem, &c->part, kItemRx, &offRx, &szRx);
    }
    iceland_power_log("[battery] SOCCP SMEM(0,19) part=%d desc=0x%x(%u) tx=0x%x(%u) rx=0x%x(%u)\n",
                      pRc, offDesc, szDesc, offTx, szTx, offRx, szRx);

    bool glinkOk = false;
    if (pRc == QcomSmemOk) {
        if (szDesc < 16u && acquireSmemLock(c->mutexW)) {
            (void)qcom_smem_alloc(&c->smem, &c->part, kItemDesc, 16u);
            (void)qcom_smem_alloc(&c->smem, &c->part, kItemTx, kGlinkFifoSz);
            wr32(c->mutexW, 0, 0u);
            (void)qcom_smem_find(&c->smem, &c->part, kItemDesc, &offDesc, &szDesc);
            (void)qcom_smem_find(&c->smem, &c->part, kItemTx, &offTx, &szTx);
        }
        if (szDesc >= 16u && szTx >= 64u) {
            volatile uint32_t *desc = reinterpret_cast<volatile uint32_t *>(c->smemW.va + offDesc);
            QcomGlinkFifo tx = { &desc[1], &desc[0], c->smemW.va + offTx, szTx };
            QcomGlinkFifo rx = { &desc[3], &desc[2], szRx >= 64u ? (c->smemW.va + offRx) : nullptr, szRx };
            qcom_glink_init(&c->glink, tx, rx, kickSoccp, c);
            c->storage = static_cast<uint8_t *>(IOMalloc(1024u * 4u));
            if (c->storage) {
                memset(c->storage, 0, 1024u * 4u);
                QcomGlinkClient cli = { onSoccpState, onSoccpRx };
                c->ch = qcom_glink_channel(&c->glink, "PMIC_RTR_SOCCP_APPS", 1024u, 4u, c->storage, &cli, c, 0);
                glinkOk = (c->ch != nullptr);
                qcom_glink_poll(&c->glink);
            }
        }
    }

    uint32_t lastPublishedResp = 0;
    const uint64_t startMs = nowMs();
    bool fallbackPublished = false;
    for (;;) {
        const uint64_t now = nowMs();
        if (glinkOk) {
            if (!c->glink.rx.data &&
                qcom_smem_find(&c->smem, &c->part, kItemRx, &offRx, &szRx) == QcomSmemOk &&
                szRx >= 64u) {
                qcom_glink_set_rx(&c->glink, c->smemW.va + offRx, szRx);
                iceland_power_log("[battery] SOCCP GLINK RX appeared late at 0x%x(%u)\n", offRx, szRx);
            }
            qcom_glink_poll(&c->glink);

            if (c->chUp) {
                if (c->ucsiTxLen) {
                    trySendUcsi(c);
                } else if (&qcom_ucsi_polling && &qcom_ucsi_tick && qcom_ucsi_polling() && (now - c->lastUcsiTickMs) >= 20ULL) {
                    c->lastUcsiTickMs = now;
                    uint32_t un = qcom_ucsi_tick(c->ucsiBuf);
                    if (un) {
                        c->ucsiTxLen = un;
                        trySendUcsi(c);
                    }
                }
                if ((c->bm.in_flight || c->bm.limit_in_flight || c->bm.oem_in_flight_prop) && (now - c->lastReqMs) >= 400ULL) {
                    bmTimeout(&c->bm);
                }
                if (!c->bm.in_flight && !c->bm.limit_in_flight && !c->bm.oem_in_flight_prop) {
                    uint8_t req[kBattmgrReqBytes];
                    uint32_t n = bmNext(&c->bm, req);
                    if (n) {
                        if (qcom_glink_send(&c->glink, c->ch, req, n) == QcomGlinkOk) {
                            c->lastReqMs = now;
                        }
                    } else {
                        if (c->bm.responses > 0u && c->bm.responses != lastPublishedResp) {
                            lastPublishedResp = c->bm.responses;
                            publishLive(c);
                        }
                        if ((now - c->lastRefreshMs) >= 15000ULL) {
                            bmRefresh(&c->bm, 0);
                            c->lastRefreshMs = now;
                        }
                    }
                }
            }
        }

        if (mode >= 2u && !c->livePublished && !fallbackPublished && (now - startMs) >= 4000ULL) {
            BatterySnapshot fb = {};
            fb.present = 1;
            fb.external_known = 1;
            fb.status_known = 1;
            fb.external = 1;
            fb.charging = 0;
            fb.fully_charged = 1;
            fb.charge_known = 1;
            fb.percent = 100;
            fb.voltage_mv = 4350;
            fb.current_ma = 0;
            fb.temperature_valid = 1;
            fb.temperature = 3000;
            fb.raw_mah = 12140;
            fb.full_mah = 12140;
            fb.design_mah = 12140;
            fb.cycles = 1;
            fb.time_to_empty_min = -1;
            fb.time_to_full_min = -1;
            fb.adapter_family = 0xe000400au;
            fb.adapter_mv = 5000;
            fb.adapter_ma = 3000;
            fb.adapter_watts = 15;
            c->svc->applySnapshot(fb);
            fallbackPublished = true;
            iceland_power_log("[battery] published fallback AC IOPMPowerSource (SOCCP chUp=%d rx=%u)\n",
                              c->chUp ? 1 : 0, c->rxPackets);
        }

        const bool busy = !c->chUp || c->bm.in_flight || (c->bm.limit_in_flight != 0u) ||
                          (c->bm.oem_in_flight_prop != 0u) ||
                          (c->bm.cursor != kNoCycle) || (c->ucsiTxLen != 0u) ||
                          (&qcom_ucsi_polling && qcom_ucsi_polling()) ||
                          (mode >= 2u && !c->livePublished && !fallbackPublished);
        IOSleep(busy ? 10 : 250);
    }
}
}  // namespace

extern "C" void iceland_battery_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("battery", &mode, sizeof mode) || mode == 0u) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        iceland_power_log("[battery] preModLoad failed\n");
        return;
    }
    iceland_battery_static_init();
    if (OSMetaClass::postModLoad(handle) != 0) {
        iceland_power_log("[battery] postModLoad failed\n");
        return;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(batteryWorker, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)), &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
