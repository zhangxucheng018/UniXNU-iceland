// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) ADSP + SMEM + SMP2P + GLINK + RPMh bring-up.
// Verified SM8850P live DT constants:
//   SMEM 0x81d00000 (2 MiB), TCSR mutex 3 at 0x01f43000, IPCC 0x01106000 (SPI 0xf6 = 246),
//   AOSS QMP 0x0c300000 (0x400), APPS RSC DRV2 0x18920000 (TCS 0xd00, SPI 5), CMDDB 0x80c60000,
//   adspslpi 0xa1400000 (80 MiB), adsp_dtb 0xa1380000 (512 KiB).
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "QcomGlink.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "ShengAdsp.h"
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
volatile int32_t native_adsp_stats[16] = {};
}

namespace {
constexpr uint64_t kSmem     = 0x81d00000ULL, kSmemSize = 0x200000ULL;
constexpr uint64_t kMutex    = 0x01f40000ULL + 3ULL * 0x1000ULL;
constexpr uint64_t kIpcc     = 0x01106000ULL;
constexpr uint64_t kAoss     = 0x0c300000ULL;
constexpr uint64_t kRscDrv   = 0x18920000ULL;
constexpr uint64_t kCmdDb    = 0x81c60000ULL, kCmdDbSize = 0x20000ULL;
constexpr uint32_t kSpiIpcc  = 0xf6u;  // 246
constexpr uint32_t kRemotePid = 2u;    // LPASS/ADSP
constexpr uint32_t kItemIn = 443u, kItemOut = 429u;
constexpr uint32_t kItemGlinkDesc = 478u, kItemGlinkTx = 479u, kItemGlinkRx = 480u;
constexpr uint32_t kGlinkFifo = 0x4000u;
constexpr unsigned kMaxClients = 4u, kQueueLen = 8u;

struct Win { IOMemoryMap *map = nullptr; volatile uint8_t *va = nullptr; };
bool mapWin(Win &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    w.map = m ? m->map(kIOMapAnywhere | cache) : nullptr;
    if (m) m->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
inline uint32_t rd32(const Win &w, uint64_t off) { return *reinterpret_cast<volatile uint32_t *>(w.va + off); }
inline void wr32(const Win &w, uint64_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(w.va + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

struct QueuedMsg { uint32_t len; uint8_t data[SHENG_ADSP_MAX_MESSAGE]; };
}  // namespace

struct ShengAdspChannel {
    char name[QCOM_GLINK_NAME];
    uint32_t intent_size, intent_count;
    int initiator;
    ShengAdspClient client;
    void *context;
    QcomGlinkChannel *ch;
    uint8_t *storage;
    QueuedMsg *queue;
    uint32_t qHead, qCount;
};

namespace {
Win gSmemW, gMutex, gIpcc, gAoss, gRsc;
QcomSmem gSmem;
QcomSmemPartition gPart;
QcomGlink gGlink;
bool gGlinkReady = false;
IOLock *gLock = nullptr;
ShengAdspChannel *gClients[kMaxClients] = {};
unsigned gClientCount = 0;
volatile uint32_t gPending = 0;

void ringIpcc(uint32_t client, uint32_t signal) {
    if (!gIpcc.va) return;
    // IPCC_REG_SEND_ID at +0x000c (protocol 0 MPROC): client << 16 | signal
    wr32(gIpcc, 0x000cu, (client << 16) | (signal & 0xffffu));
}

void kickGlink(void *) { ringIpcc(3u, 0u); }  // LPASS client 3, signal 0 = GLINK

void ipccIrq(void *) {
    if (!gIpcc.va) return;
    native_adsp_stats[2] = native_adsp_stats[2] + 1;
    // Drain IPCC_REG_RECV_ID (+0x0010)
    for (unsigned n = 0; n < 16u; ++n) {
        uint32_t v = rd32(gIpcc, 0x0010u);
        if (v == 0xffffffffu) break;
        wr32(gIpcc, 0x0018u, v);  // IPCC_REG_RECV_SIGNAL_CLEAR
        uint32_t cli = (v >> 16) & 0xffffu;
        uint32_t sig = v & 0xffffu;
        if (cli == 3u && sig == 0u) __atomic_fetch_or(&gPending, 2u, __ATOMIC_RELEASE);
        if (cli == 3u && sig == 2u) __atomic_fetch_or(&gPending, 1u, __ATOMIC_RELEASE);
    }
    if (gLock) IOLockWakeup(gLock, const_cast<uint32_t *>(&gPending), false);
}

void onGlinkState(void *ctx, QcomGlinkChannel *, int up) {
    ShengAdspChannel *c = static_cast<ShengAdspChannel *>(ctx);
    if (c && c->client.state) c->client.state(c->context, up);
}

void onGlinkRx(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    ShengAdspChannel *c = static_cast<ShengAdspChannel *>(ctx);
    native_adsp_stats[9] = native_adsp_stats[9] + 1;
    if (c && c->client.receive) c->client.receive(c->context, data, len);
}

bool acquireSmemLock() {
    if (!gMutex.va) return false;
    for (unsigned t = 0; t < 2000u; ++t) {
        wr32(gMutex, 0, 1u);
        if (rd32(gMutex, 0) == 1u) return true;
        IODelay(10);
    }
    return false;
}
void releaseSmemLock() { if (gMutex.va) wr32(gMutex, 0, 0u); }

void attachPendingClients() {
    if (!gGlinkReady || !gLock) return;
    IOLockLock(gLock);
    for (unsigned i = 0; i < gClientCount; ++i) {
        ShengAdspChannel *c = gClients[i];
        if (!c || c->ch) continue;
        QcomGlinkClient cli = { onGlinkState, onGlinkRx };
        size_t storSz = (size_t)c->intent_size * c->intent_count;
        c->storage = static_cast<uint8_t *>(IOMalloc(storSz));
        if (c->storage) {
            memset(c->storage, 0, storSz);
            c->ch = qcom_glink_channel(&gGlink, c->name, c->intent_size, c->intent_count, c->storage,
                                       &cli, c, c->initiator);
        }
    }
    IOLockUnlock(gLock);
}

void drainQueues() {
    if (!gGlinkReady || !gLock) return;
    IOLockLock(gLock);
    for (unsigned i = 0; i < gClientCount; ++i) {
        ShengAdspChannel *c = gClients[i];
        if (!c || !c->ch || !c->queue) continue;
        while (c->qCount > 0u) {
            QueuedMsg *m = &c->queue[c->qHead];
            int r = qcom_glink_send(&gGlink, c->ch, m->data, m->len);
            if (r == QcomGlinkAgain) break;
            if (r == QcomGlinkOk) native_adsp_stats[10] = native_adsp_stats[10] + 1;
            c->qHead = (c->qHead + 1u) % kQueueLen;
            c->qCount--;
        }
    }
    IOLockUnlock(gLock);
}

void adspWorker(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    IOSleep(1500);
    IOLog("iceland-adsp: starting SM8850P ADSP probe (mode=%u)\n", mode);

    if (!mapWin(gSmemW, kSmem, kSmemSize) || !mapWin(gMutex, kMutex, 0x1000) ||
        !mapWin(gIpcc, kIpcc, 0x1000) || !mapWin(gAoss, kAoss, 0x1000) ||
        !mapWin(gRsc, kRscDrv, 0x10000)) {
        native_adsp_stats[0] = -1;
        IOLog("iceland-adsp: MMIO map failed\n");
        thread_terminate(current_thread());
        return;
    }
    native_adsp_stats[0] = 1;

    gSmem = { gSmemW.va, (uint32_t)kSmemSize };
    int pRc = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart);
    uint32_t itemMask = (pRc == QcomSmemOk) ? (1u << 8) : 0u;
    uint32_t offIn = 0, szIn = 0, offOut = 0, szOut = 0;
    uint32_t offDesc = 0, szDesc = 0, offTx = 0, szTx = 0, offRx = 0, szRx = 0;
    if (pRc == QcomSmemOk) {
        if (qcom_smem_find(&gSmem, &gPart, kItemIn, &offIn, &szIn) == QcomSmemOk) itemMask |= 1u << 0;
        if (qcom_smem_find(&gSmem, &gPart, kItemOut, &offOut, &szOut) == QcomSmemOk) itemMask |= 1u << 1;
        if (qcom_smem_find(&gSmem, &gPart, kItemGlinkDesc, &offDesc, &szDesc) == QcomSmemOk) itemMask |= 1u << 2;
        if (qcom_smem_find(&gSmem, &gPart, kItemGlinkTx, &offTx, &szTx) == QcomSmemOk) itemMask |= 1u << 3;
        if (qcom_smem_find(&gSmem, &gPart, kItemGlinkRx, &offRx, &szRx) == QcomSmemOk) itemMask |= 1u << 4;
    }
    uint32_t drvId = rd32(gRsc, 0u);
    native_adsp_stats[4] = (int32_t)itemMask;
    native_adsp_stats[6] = (int32_t)drvId;
    native_adsp_stats[0] = 2;

    // Inspect cmd-db for lcx.lvl / lmx.lvl using IOMalloc (zero static BSS)
    uint32_t lcxAddr = 0, lmxAddr = 0;
    Win cmdDbWin;
    if (mapWin(cmdDbWin, kCmdDb, kCmdDbSize)) {
        uint8_t *copy = static_cast<uint8_t *>(IOMalloc(kCmdDbSize));
        if (copy) {
            for (size_t i = 0; i < kCmdDbSize; i += 4)
                *reinterpret_cast<uint32_t *>(copy + i) = rd32(cmdDbWin, i);
            QcomRpmhResource r = {};
            if (qcom_cmd_db_find(copy, kCmdDbSize, "lcx.lvl", &r) == QcomRpmhOk) lcxAddr = r.address;
            if (qcom_cmd_db_find(copy, kCmdDbSize, "lmx.lvl", &r) == QcomRpmhOk) lmxAddr = r.address;
            IOFree(copy, kCmdDbSize);
        }
        if (cmdDbWin.map) cmdDbWin.map->release();
    }

    IOLog("iceland-adsp: survey smem_part=%d items=0x%x rsc_drv=0x%08x lcx=0x%x lmx=0x%x\n",
          pRc, itemMask, drvId, lcxAddr, lmxAddr);
    if (mode < 2u || pRc != QcomSmemOk) {
        thread_terminate(current_thread());
        return;
    }

    // Attach IPCC interrupt and set up GLINK over SMEM if FIFOs exist or can be allocated
    armcpu_spi_attach(32u + kSpiIpcc, false, ipccIrq, nullptr, nullptr, nullptr);
    wr32(gIpcc, 0x001cu, (3u << 16) | 0u);  // enable LPASS GLINK signal 0
    wr32(gIpcc, 0x001cu, (3u << 16) | 2u);  // enable LPASS SMP2P signal 2

    if (!(itemMask & (1u << 2)) && acquireSmemLock()) {
        qcom_smem_alloc(&gSmem, &gPart, kItemGlinkDesc, 16u);
        qcom_smem_alloc(&gSmem, &gPart, kItemGlinkTx, kGlinkFifo);
        releaseSmemLock();
        qcom_smem_find(&gSmem, &gPart, kItemGlinkDesc, &offDesc, &szDesc);
        qcom_smem_find(&gSmem, &gPart, kItemGlinkTx, &offTx, &szTx);
    }

    if (szDesc >= 16u && szTx >= 64u) {
        volatile uint32_t *desc = reinterpret_cast<volatile uint32_t *>(gSmemW.va + offDesc);
        QcomGlinkFifo tx = { &desc[1], &desc[0], gSmemW.va + offTx, szTx };
        QcomGlinkFifo rx = { &desc[3], &desc[2], szRx ? (gSmemW.va + offRx) : nullptr, szRx };
        qcom_glink_init(&gGlink, tx, rx, kickGlink, nullptr);
        gGlinkReady = true;
        native_adsp_stats[0] = 12;
        attachPendingClients();
        qcom_glink_poll(&gGlink);
        IOLog("iceland-adsp: GLINK ready desc=0x%x tx=0x%x(%u) rx=0x%x(%u)\n",
              offDesc, offTx, szTx, offRx, szRx);
    } else {
        IOLog("iceland-adsp: GLINK FIFOs unavailable (desc=%u tx=%u); audio HAL still publishes locally\n",
              szDesc, szTx);
    }

    for (;;) {
        if (gGlinkReady) {
            attachPendingClients();
            if (!gGlink.rx.data && qcom_smem_find(&gSmem, &gPart, kItemGlinkRx, &offRx, &szRx) == QcomSmemOk && szRx >= 64u) {
                qcom_glink_set_rx(&gGlink, gSmemW.va + offRx, szRx);
            }
            qcom_glink_poll(&gGlink);
            drainQueues();
        }
        IOSleep(25);
    }
}
}  // namespace

extern "C" ShengAdspChannel *sheng_adsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count,
                                                int initiator, const ShengAdspClient *client, void *context) {
    if (!name || !client || !intent_size || !intent_count) return nullptr;
    if (!gLock) gLock = IOLockAlloc();
    IOLockLock(gLock);
    if (gClientCount >= kMaxClients) { IOLockUnlock(gLock); return nullptr; }
    ShengAdspChannel *c = static_cast<ShengAdspChannel *>(IOMalloc(sizeof(ShengAdspChannel)));
    if (!c) { IOLockUnlock(gLock); return nullptr; }
    memset(c, 0, sizeof(*c));
    strlcpy(c->name, name, sizeof(c->name));
    c->intent_size = intent_size;
    c->intent_count = intent_count;
    c->initiator = initiator;
    c->client = *client;
    c->context = context;
    c->queue = static_cast<QueuedMsg *>(IOMalloc(sizeof(QueuedMsg) * kQueueLen));
    gClients[gClientCount++] = c;
    IOLockUnlock(gLock);
    return c;
}

extern "C" int sheng_adsp_send(ShengAdspChannel *channel, const void *data, uint32_t length) {
    if (!channel || !data || !length || length > SHENG_ADSP_MAX_MESSAGE || !channel->queue || !gLock) return -2;
    IOLockLock(gLock);
    if (channel->qCount >= kQueueLen) { IOLockUnlock(gLock); return -1; }
    uint32_t idx = (channel->qHead + channel->qCount) % kQueueLen;
    channel->queue[idx].len = length;
    memcpy(channel->queue[idx].data, data, length);
    channel->qCount++;
    IOLockUnlock(gLock);
    return 0;
}

extern "C" void iceland_adsp_start(unsigned mode) {
    if (!gLock) gLock = IOLockAlloc();
    thread_t th = nullptr;
    if (kernel_thread_start(adspWorker, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)), &th) == KERN_SUCCESS)
        thread_deallocate(th);
}
