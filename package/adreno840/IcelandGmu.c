// SPDX-License-Identifier: BSD-2-Clause-Patent
// Cold start of OPD2513's Adreno 840 GMU.
#include "IcelandGmu.h"

static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static int in_range(uint32_t address, uint32_t bytes, uint32_t base, uint32_t size) {
    return address >= base && address - base < size && bytes <= size - (address - base);
}

int igm_plan(const uint8_t *firmware, size_t bytes, const struct igm_config *c, struct igm_block *blocks, unsigned capacity,
             unsigned *count, unsigned *small) {
    *count = 0;
    *small = 0;
    if (!firmware || !c) return -1;
    unsigned n = 0;
    for (size_t at = 0; at < bytes;) {
        if (bytes - at < 16) return -1;
        uint32_t address = le32(firmware + at), size = le32(firmware + at + 4);
        size_t payload = at + 16;
        if (size > bytes - payload) return -1;
        at = payload + size;
        if (!size) continue;
        if (size < 4) {++*small; continue;}
        if (size & 3) return -1;
        struct igm_block b = {address, size, (uint32_t)payload, 0};
        if (in_range(address, size, 0, IGM_TCM_BYTES)) b.dest = IGM_DEST_ITCM;
        else if (in_range(address, size, IGM_DTCM_BASE, IGM_TCM_BYTES)) b.dest = IGM_DEST_DTCM;
        else if (in_range(address, size, c->icache.iova, c->icache.bytes)) b.dest = IGM_DEST_ICACHE;
        else if (in_range(address, size, c->dummy.iova, c->dummy.bytes)) b.dest = IGM_DEST_DUMMY;
        else return -1;
        if (n == capacity) return -1;
        blocks[n++] = b;
    }
    *count = n;
    return n ? 0 : -1;
}

static int rd(const struct igm_io *io, unsigned w, uint32_t off, uint32_t *v) {return io->read32(io->cookie, w, off, v);}
static int wr(const struct igm_io *io, unsigned w, uint32_t off, uint32_t v) {return io->write32(io->cookie, w, off, v);}
static int grd(const struct igm_io *io, uint32_t dword, uint32_t *v) {return rd(io, IGM_WIN_GMU, IGM_GMU(dword), v);}
static int gwr(const struct igm_io *io, uint32_t dword, uint32_t v) {return wr(io, IGM_WIN_GMU, IGM_GMU(dword), v);}
static void barrier(const struct igm_io *io) {if (io->barrier) io->barrier(io->cookie);}
static void delay(const struct igm_io *io, unsigned us) {if (io->delay_us) io->delay_us(io->cookie, us);}

static uint32_t tcm_dword(const struct igm_block *b, uint32_t at) {
    return b->dest == IGM_DEST_ITCM ? IGM_CM3_ITCM_START + (b->address + at) / 4 : IGM_CM3_DTCM_START + (b->address - IGM_DTCM_BASE + at) / 4;
}
static volatile uint32_t *buffer_word(const struct igm_config *c, const struct igm_block *b, uint32_t at) {
    const struct igm_memory *m = b->dest == IGM_DEST_ICACHE ? &c->icache : &c->dummy;
    return m->cpu + (b->address - m->iova + at) / 4;
}
static int faulted(const struct igm_io *io, struct igm_result *r) {
    if (grd(io, IGM_AO_HOST_INTERRUPT_STATUS, &r->ao_status) || grd(io, IGM_GMU2HOST_INTR_INFO, &r->gmu2host)) return -1;
    return (r->ao_status & IGM_GMU_AO_FATAL) || (r->gmu2host & IGM_CM3_FAULT);
}
static enum igm_status fail(const struct igm_io *io, struct igm_result *r, enum igm_status status) {
    if (r->phase >= 6) {gwr(io, IGM_CM3_SYSRESET, 1); barrier(io);}
    return r->status = status;
}

enum igm_status igm_cold_start(const struct igm_io *io, const struct igm_config *c, struct igm_result *r) {
    __builtin_memset(r, 0, sizeof *r);
    if (!io || !io->read32 || !io->write32 || !c || !c->hfi_init || !c->icache.cpu || !c->dummy.cpu || !c->log.cpu || !c->hfi.cpu ||
        c->icache.iova != 0x4000 || c->icache.bytes != 0xffc000 || c->dummy.iova != 0x60000000 || c->dummy.bytes != 0x4000 ||
        c->log.bytes != 0x4000 || (c->log.iova & 0xfff) || c->hfi.bytes != 0x4000 || (c->hfi.iova & 0xfff))
        return r->status = IGM_ARGUMENT;
    r->phase = 1;
    struct igm_block blocks[IGM_MAX_BLOCKS];
    unsigned count = 0;
    if (igm_plan(c->firmware, c->firmware_bytes, c, blocks, IGM_MAX_BLOCKS, &count, &r->small)) return r->status = IGM_FIRMWARE;
    r->blocks = count;
    if (grd(io, IGM_CM3_SYSRESET, &r->sysreset) || grd(io, IGM_HFI_CTRL_STATUS, &r->hfi_before) ||
        rd(io, IGM_WIN_CXMISC, IGM_CX_TCM_RET_CNTL, &r->tcm_ret) || rd(io, IGM_WIN_RSCC, IGM_RSC_STATUS0, &r->rsc_status) ||
        rd(io, IGM_WIN_RSCC, IGM_RSCC_SEQ_BUSY, &r->seq_busy) || grd(io, IGM_RSCC_CONTROL_ACK, &r->rscc_ack))
        return r->status = IGM_IO;
    if (r->sysreset != 1) return r->status = IGM_NOT_IN_RESET;
    if (r->hfi_before & 1) return r->status = IGM_STALE_HFI;
    if (gwr(io, IGM_AO_HOST_INTERRUPT_CLR, 0xffffffffu) || gwr(io, IGM_AO_HOST_INTERRUPT_MASK, ~IGM_GMU_AO_FATAL)) return fail(io, r, IGM_IO);
    r->phase = 2;
    if (gwr(io, IGM_CX_FALNEXT_INTF, 1) || gwr(io, IGM_CX_FAL_INTF, 1)) return fail(io, r, IGM_IO);
    r->phase = 3;
    const struct igm_memory *zero[] = {&c->icache, &c->dummy, &c->log};
    for (unsigned m = 0; m < 3; ++m) for (uint32_t i = 0; i < zero[m]->bytes / 4; ++i) zero[m]->cpu[i] = 0;
    if (c->debug.cpu) for (uint32_t i = 0; i < c->debug.bytes / 4; ++i) c->debug.cpu[i] = 0;
    if (c->hfi_init(c->hfi_cookie, c->hfi.cpu, c->hfi.bytes, c->hfi.iova)) return fail(io, r, IGM_HFI_INIT);
    for (unsigned i = 0; i < count; ++i) {
        const struct igm_block *b = blocks + i;
        for (uint32_t at = 0; at < b->bytes; at += 4) {
            uint32_t word = le32(c->firmware + b->payload_offset + at);
            if (b->dest == IGM_DEST_ITCM || b->dest == IGM_DEST_DTCM) {
                if (gwr(io, tcm_dword(b, at), word)) return fail(io, r, IGM_IO);
            } else *buffer_word(c, b, at) = word;
        }
        if (b->dest == IGM_DEST_ITCM) r->itcm_bytes += b->bytes;
        else if (b->dest == IGM_DEST_DTCM) r->dtcm_bytes += b->bytes;
        else r->memory_bytes += b->bytes;
    }
    barrier(io);
    r->phase = 4;
    for (unsigned i = 0; i < count; ++i) {
        const struct igm_block *b = blocks + i;
        for (uint32_t at = 0; at < b->bytes; at += 4) {
            uint32_t want = le32(c->firmware + b->payload_offset + at), got = 0;
            if (b->dest == IGM_DEST_ITCM || b->dest == IGM_DEST_DTCM) {
                if (grd(io, tcm_dword(b, at), &got)) return fail(io, r, IGM_IO);
            } else got = *buffer_word(c, b, at);
            if (got != want) {
                r->mismatch_dword = b->dest <= IGM_DEST_DTCM ? tcm_dword(b, at) : b->address + at;
                r->mismatch_got = got; r->mismatch_want = want;
                return fail(io, r, IGM_READBACK);
            }
        }
    }
    r->phase = 5;
    if (gwr(io, IGM_CM3_FW_INIT_RESULT, 0) || gwr(io, IGM_CM3_BOOT_CONFIG, 2) || gwr(io, IGM_HFI_QTBL_ADDR, c->hfi.iova) ||
        gwr(io, IGM_HFI_QTBL_INFO, 1) || gwr(io, IGM_AHB_FENCE_RANGE_0, IGM_FENCE_RANGE) || gwr(io, IGM_CM3_CFG, 0x4052) ||
        gwr(io, IGM_GENERAL_10, IGM_GMU_CHIPID) || gwr(io, IGM_GENERAL_8, (c->log.iova & 0xfffff000u) | (c->log.bytes / 0x1000 - 1)))
        return fail(io, r, IGM_IO);
    for (unsigned i = 0; i < 4; ++i) if (wr(io, IGM_WIN_GPU, IGM_GBIF_QSB_SIDE(i), IGM_GBIF_QSB)) return fail(io, r, IGM_IO);
    if (wr(io, IGM_WIN_GPU, IGM_GBIF_CX_CONFIG, IGM_GBIF_CX) || wr(io, IGM_WIN_GPU, IGM_GBIF_CX_CONFIG, IGM_GBIF_CX) ||
        gwr(io, IGM_MRC_GBIF_QOS_CTRL, 0x33) || gwr(io, IGM_SYS_BUS_CONFIG, 1) || gwr(io, IGM_ICACHE_CONFIG, 1) ||
        gwr(io, IGM_DCACHE_CONFIG, 1))
        return fail(io, r, IGM_IO);
    if (grd(io, IGM_CM3_DTCM_START + 0xff8, &r->version)) return fail(io, r, IGM_IO);
    r->mask = r->version <= 0x20010004u ? 0xffffffffu : 0x1ffu;
    r->ready = r->version <= 0x20010004u ? 0xbabefaceu : 0x100u;
    if (gwr(io, IGM_CM3_SYSRESET, 1) || gwr(io, IGM_GENERAL_9, 0)) return fail(io, r, IGM_IO);
    barrier(io);
    r->phase = 6;
    if (gwr(io, IGM_CM3_SYSRESET, 0)) return fail(io, r, IGM_IO);
    barrier(io);
    for (;;) {
        ++r->fw_polls;
        int f = faulted(io, r);
        if (f < 0 || grd(io, IGM_CM3_FW_INIT_RESULT, &r->fw_init)) return fail(io, r, IGM_IO);
        if (f) return fail(io, r, IGM_FAULT);
        if ((r->fw_init & r->mask) == r->ready) break;
        if (r->fw_polls >= 1000) {grd(io, IGM_PWR_CLK_STATUS, &r->pwr_clk); return fail(io, r, IGM_FW_TIMEOUT);}
        delay(io, 100);
    }
    r->phase = 7;
    if (gwr(io, IGM_HFI_CTRL_INIT, 1)) return fail(io, r, IGM_IO);
    barrier(io);
    for (;;) {
        ++r->hfi_polls;
        int f = faulted(io, r);
        if (f < 0 || grd(io, IGM_HFI_CTRL_STATUS, &r->hfi_status)) return fail(io, r, IGM_IO);
        if (f) return fail(io, r, IGM_FAULT);
        if (r->hfi_status & 1) break;
        if (r->hfi_polls >= 100) return fail(io, r, IGM_HFI_TIMEOUT);
        delay(io, 100);
    }
    r->phase = 8;
    grd(io, IGM_PWR_CLK_STATUS, &r->pwr_clk);
    return r->status = IGM_OK;
}
