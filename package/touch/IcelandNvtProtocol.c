// SPDX-License-Identifier: Apache-2.0
// OnePlus Pad 3 Pro (OPD2513) Novatek NT36536 cascade host-download & coordinate protocol.
#include "IcelandNvtProtocol.h"
#include <string.h>

#define EVENT_HOST_CMD          0x50u
#define EVENT_RESET_COMPLETE    0x60u
#define EVENT_FWINFO            0x78u
#define RESET_STATE_INIT        0xa0u
#define RESET_STATE_MAX         0xafu
#define HOST_CMD_ENABLE_FW_CRC  0xaeu
#define TX_AUTO_COPY_MODE2_EN   0x56u

// NT36536 cascade memory map verified directly from OPD2513 stock NT36536 module & boot logs:
// chip_ver_trim=0x1FB104, swrst_sif=0x1FB43E, bld_spe_pups=0x1FB535, auto_copy=2 (0x56), hw_crc=2.
static const struct nvt_map map_nt36536_cascade = {
    .name            = "NT36536-cascade",
    .event_buf       = 0x130900u,
    .boot_rdy        = 0x1FB50Du,
    .tx_auto_copy_en = 0x1FC825u,
    .spi_dma_tx_info = 0x1FC814u,
    .ilm_des         = 0x1FCC30u,
    .ilm_length      = 0x1FCC34u,
    .dlm_des         = 0x1FCC40u,
    .dlm_length      = 0x1FCC44u,
    .g_ilm_checksum  = 0x1FCC38u,
    .g_dlm_checksum  = 0x1FCC48u,
    .r_ilm_checksum  = 0x1FCC7Cu,
    .r_dlm_checksum  = 0x1FCC80u,
    .bld_ilm_dlm_crc = 0x1FB532u,
    .bld_spe_pups    = 0x1FB535u,
    .enb_casc_addr   = 0x1FB12Cu,
    .enb_casc_mask   = 0x01u,
    .auto_copy_mode  = 2u,
};

static const struct nvt_map map_nt36536_alt = {
    .name            = "NT36536-cascade-11c400",
    .event_buf       = 0x11C400u,
    .boot_rdy        = 0x1FB50Du,
    .tx_auto_copy_en = 0x1FC825u,
    .spi_dma_tx_info = 0x1FC814u,
    .ilm_des         = 0x1FCC30u,
    .ilm_length      = 0x1FCC34u,
    .dlm_des         = 0x1FCC40u,
    .dlm_length      = 0x1FCC44u,
    .g_ilm_checksum  = 0x1FCC38u,
    .g_dlm_checksum  = 0x1FCC48u,
    .r_ilm_checksum  = 0x1FCC7Cu,
    .r_dlm_checksum  = 0x1FCC80u,
    .bld_ilm_dlm_crc = 0x1FB532u,
    .bld_spe_pups    = 0x1FB535u,
    .enb_casc_addr   = 0x1FB12Cu,
    .enb_casc_mask   = 0x01u,
    .auto_copy_mode  = 2u,
};

static int bus_write(struct nvt_chip *c, size_t len) {
    if (len > NVT_TRANSFER_LEN + 1u) return NVT_ERR_PARAM;
    c->scratch[0] |= 0x80u;
    return c->bus->xfer(c->bus->ctx, c->scratch, NULL, len) ? NVT_ERR_BUS : 0;
}

static void delay_ms(struct nvt_chip *c, unsigned ms) {
    if (c->bus && c->bus->delay_ms) c->bus->delay_ms(c->bus->ctx, ms);
}

int nvt_set_page(struct nvt_chip *c, uint32_t addr) {
    c->scratch[0] = 0xffu;
    c->scratch[1] = (uint8_t)((addr >> 15) & 0xffu);
    c->scratch[2] = (uint8_t)((addr >> 7) & 0xffu);
    return bus_write(c, 3u);
}

int nvt_write(struct nvt_chip *c, uint32_t addr, const uint8_t *data, size_t len) {
    if (!len || len > NVT_TRANSFER_LEN) return NVT_ERR_PARAM;
    int r = nvt_set_page(c, addr);
    if (r) return r;
    c->scratch[0] = (uint8_t)(addr & 0x7fu);
    memcpy(c->scratch + 1, data, len);
    return bus_write(c, len + 1u);
}

int nvt_write_byte(struct nvt_chip *c, uint32_t addr, uint8_t value) {
    return nvt_write(c, addr, &value, 1u);
}

static int read_at(struct nvt_chip *c, uint32_t offset7, uint8_t *out, size_t len) {
    if (!len || len > NVT_READ_MAX) return NVT_ERR_PARAM;
    memset(c->scratch, 0, len + 2u);
    c->scratch[0] = (uint8_t)(offset7 & 0x7fu);
    if (c->bus->xfer(c->bus->ctx, c->scratch, c->rxbuf, len + 2u)) return NVT_ERR_BUS;
    memcpy(out, c->rxbuf + 2, len);
    return 0;
}

int nvt_read(struct nvt_chip *c, uint32_t addr, uint8_t *out, size_t len) {
    int r = nvt_set_page(c, addr);
    if (r) return r;
    return read_at(c, addr & 0x7fu, out, len);
}

uint32_t nvt_crc32_words(const uint8_t *data, size_t len, size_t avail) {
    uint32_t checksum = 0xffffffffu;
    size_t words = (len + 4u) / 4u;
    for (size_t i = 0; i < words; ++i) {
        uint32_t w = 0;
        for (unsigned b = 0; b < 4u; ++b) {
            size_t at = i * 4u + b;
            if (at < avail) w |= (uint32_t)data[at] << (8u * b);
        }
        checksum ^= w;
        for (unsigned j = 0; j < 32u; ++j)
            checksum = (checksum & 0x80000000u) ? (checksum << 1) ^ 0x04c11db7u : (checksum << 1);
    }
    return checksum;
}

static int word_at(const uint8_t *d, size_t size, size_t pos, uint32_t *out) {
    if (pos > size || size - pos < 4u) return NVT_ERR_FW;
    *out = (uint32_t)d[pos] | ((uint32_t)d[pos + 1] << 8) |
           ((uint32_t)d[pos + 2] << 16) | ((uint32_t)d[pos + 3] << 24);
    return 0;
}

// Parse NT36536 multi-header cascade image (FW_NT36536_HUAXING.img starting at offset 0x50).
int nvt_fw_parse_nt36536(struct nvt_fw *fw, const uint8_t *d, size_t size) {
    memset(fw, 0, sizeof(*fw));
    fw->data = d;
    fw->size = size;
    uint32_t end = 0;
    if (size < 0x250u || word_at(d, size, 0, &end) || end < 0x100u || end > size) return NVT_ERR_FW;
    fw->cascade_2nd_header = (d[0x20] & 0x02u) >> 1;

    // Partition 0: ILM, Partition 1: DLM
    for (unsigned list = 0; list < 2u; ++list) {
        struct nvt_fw_partition *p = &fw->part[fw->count++];
        if (word_at(d, size, list * 12u, &p->bin_addr) ||
            word_at(d, size, 4u + list * 12u, &p->sram_addr) ||
            word_at(d, size, 8u + list * 12u, &p->size)) return NVT_ERR_FW;
        if ((uint64_t)p->bin_addr + p->size > size) return NVT_ERR_FW;
        p->crc = nvt_crc32_words(d + p->bin_addr, p->size, size - p->bin_addr);
        memcpy(p->name, list == 0 ? "ILM" : "DLM", 4);
    }

    // Header 1 (at 0xf0 -> bin 0x0, size 0xff -> SRAM 0x1159a0) and optional Header 2 (at 0x1f0 -> bin 0x100, size 0xff -> SRAM 0x115aa0)
    const uint32_t hdr_slots[2] = {0xf0u, 0x1f0u};
    for (unsigned h = 0; h < (fw->cascade_2nd_header ? 2u : 1u); ++h) {
        uint32_t pos = hdr_slots[h];
        if (pos + 16u > end) break;
        uint32_t sram = 0, sz = 0, bin = 0, crc = 0;
        if (word_at(d, size, pos, &sram) || word_at(d, size, pos + 4u, &sz) ||
            word_at(d, size, pos + 8u, &bin) || word_at(d, size, pos + 12u, &crc)) return NVT_ERR_FW;
        if (sz && sram >= 0x100000u && (uint64_t)bin + sz <= size && fw->count < NVT_MAX_PARTITIONS) {
            struct nvt_fw_partition *p = &fw->part[fw->count++];
            p->sram_addr = sram;
            p->size = sz;
            p->bin_addr = bin;
            p->crc = crc;
            memcpy(p->name, h == 0 ? "Hdr1" : "Hdr2", 5);
        }
    }
    return fw->count >= 2u ? 0 : NVT_ERR_FW;
}

static int write_3(struct nvt_chip *c, uint32_t addr, uint32_t v) {
    uint8_t b[3] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16)};
    return nvt_write(c, addr, b, 3u);
}

static int write_4(struct nvt_chip *c, uint32_t addr, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    return nvt_write(c, addr, b, 4u);
}

static int write_sram_chunked(struct nvt_chip *c, const uint8_t *fw, uint32_t sram, uint32_t size, uint32_t bin) {
    // Strictly <= 64-byte chunks AND never crossing a 128-byte Novatek page boundary.
    const uint32_t kChunk = 64u;
    while (size) {
        uint32_t page_rem = 128u - (sram & 0x7fu);
        uint32_t len = size;
        if (len > kChunk) len = kChunk;
        if (len > page_rem) len = page_rem;
        int r = nvt_write(c, sram, fw + bin, len);
        if (r) return r;
        sram += len;
        bin += len;
        size -= len;
    }
    return 0;
}

static int bootloader_reset(struct nvt_chip *c) {
    int r = nvt_write_byte(c, c->swrst_sif, 0x69u);
    delay_ms(c, 5u);
    return r;
}

int nvt_identify_nt36536(struct nvt_chip *c) {
    c->chip_ver_trim = 0x1FB104u;
    c->swrst_sif     = 0x1FB43Eu;
    c->bld_spe_pups  = 0x1FB535u;
    int r = nvt_write_byte(c, 0x7FFF80u, 0x5Au);
    if (r) return r;
    delay_ms(c, 12u);

    uint8_t id[6] = {0};
    int matched = 0;
    for (unsigned retry = 0; retry < 5u && !matched; ++retry) {
        if ((r = bootloader_reset(c))) return r;
        if ((r = nvt_set_page(c, c->chip_ver_trim))) return r;
        memset(c->scratch, 0, 7u);
        c->scratch[0] = (uint8_t)(c->chip_ver_trim & 0x7fu);
        if ((r = bus_write(c, 7u))) return r;
        if ((r = read_at(c, c->chip_ver_trim & 0x7fu, id, 6u))) return r;
        memcpy(c->id, id, 6u);
        // OPD2513 NT36536: 0x15 0x0E 0x00 0x23 0x65 0x03; also accept NT36532 (0x32 0x65 0x03).
        matched = ((id[3] == 0x23u || id[3] == 0x32u) && id[4] == 0x65u && id[5] == 0x03u);
        if (!matched) delay_ms(c, 10u);
    }
    if (!matched) return NVT_ERR_CHIP;
    uint8_t casc = 0;
    if ((r = nvt_read(c, map_nt36536_cascade.enb_casc_addr, &casc, 1u))) return r;
    c->cascade = (casc & map_nt36536_cascade.enb_casc_mask) == 0;
    c->map = &map_nt36536_cascade;
    c->event_buf_addr = c->map->event_buf;
    return 0;
}

static int check_reset_state_at(struct nvt_chip *c, uint32_t event_buf, unsigned retries) {
    for (unsigned i = 0; i <= retries; ++i) {
        uint8_t b[6] = {0};
        int r = nvt_read(c, event_buf + EVENT_RESET_COMPLETE, b, 5u);
        if (r) return r;
        memcpy(c->dl_reset_state, b, 5u);
        c->dl_polls = i + 1u;
        if (b[0] >= RESET_STATE_INIT && b[0] <= RESET_STATE_MAX) return 0;
        delay_ms(c, 10u);
    }
    return NVT_ERR_TIMEOUT;
}

int nvt_download_firmware_nt36536(struct nvt_chip *c, const struct nvt_fw *fw) {
    if (!c->map || fw->count < 2u) return NVT_ERR_PARAM;
    const struct nvt_map *m = c->map;
    for (unsigned attempt = 1u; attempt <= 3u; ++attempt) {
        c->dl_attempt = attempt;
        c->dl_stage = 1u;
        int r = bootloader_reset(c);
        if (r) { c->dl_rc = r; continue; }

        c->dl_stage = 2u;
        if ((r = write_3(c, m->ilm_des, fw->part[0].sram_addr)) ||
            (r = write_3(c, m->ilm_length, fw->part[0].size)) ||
            (r = write_4(c, m->g_ilm_checksum, fw->part[0].crc)) ||
            (r = write_3(c, m->dlm_des, fw->part[1].sram_addr)) ||
            (r = write_3(c, m->dlm_length, fw->part[1].size)) ||
            (r = write_4(c, m->g_dlm_checksum, fw->part[1].crc))) {
            c->dl_rc = r; continue;
        }

        c->dl_stage = 3u;
        if (c->cascade) {
            uint8_t ac = (m->auto_copy_mode == 2u) ? TX_AUTO_COPY_MODE2_EN : 0x01u;
            if ((r = nvt_write_byte(c, m->tx_auto_copy_en, ac))) { c->dl_rc = r; continue; }
        }

        c->dl_stage = 4u;
        for (unsigned i = 0; i < fw->count; ++i) {
            const struct nvt_fw_partition *p = &fw->part[i];
            if (!p->size) continue;
            uint32_t sz = p->size + 1u;
            if ((uint64_t)p->bin_addr + sz > fw->size) sz = p->size;
            r = write_sram_chunked(c, fw->data, p->sram_addr, sz, p->bin_addr);
            if (r) break;
        }
        if (r) { c->dl_rc = r; continue; }

        c->dl_stage = 5u;
        if (c->cascade) {
            int ok = 0;
            for (unsigned i = 0; i < 200u; ++i) {
                uint8_t v = 0xffu;
                r = nvt_read(c, m->tx_auto_copy_en, &v, 1u);
                if (r) break;
                c->dl_wait_value = v;
                c->dl_polls = i + 1u;
                if (v == 0u) { ok = 1; break; }
                delay_ms(c, 1u);
            }
            if (r || !ok) { c->dl_rc = r ? r : NVT_ERR_TIMEOUT; continue; }
        }

        c->dl_stage = 6u;
        {
            uint8_t clear[7] = {0};
            (void)nvt_write(c, m->event_buf + EVENT_RESET_COMPLETE, clear, sizeof(clear));
            (void)nvt_write_byte(c, m->event_buf + EVENT_HOST_CMD, HOST_CMD_ENABLE_FW_CRC);
        }

        c->dl_stage = 7u;
        if ((r = nvt_write_byte(c, m->boot_rdy, 0x01u))) { c->dl_rc = r; continue; }
        delay_ms(c, 15u);

        // Read HW CRC diagnostics regardless of outcome
        {
            uint8_t b[4] = {0};
            if (!nvt_read(c, m->bld_ilm_dlm_crc, b, 1u)) c->crc_flags = b[0];
            if (!nvt_read(c, m->g_ilm_checksum, b, 4u)) c->crc_golden[0] = (uint32_t)b[0] | ((uint32_t)b[1]<<8) | ((uint32_t)b[2]<<16) | ((uint32_t)b[3]<<24);
            if (!nvt_read(c, m->r_ilm_checksum, b, 4u)) c->crc_result[0] = (uint32_t)b[0] | ((uint32_t)b[1]<<8) | ((uint32_t)b[2]<<16) | ((uint32_t)b[3]<<24);
            if (!nvt_read(c, m->g_dlm_checksum, b, 4u)) c->crc_golden[1] = (uint32_t)b[0] | ((uint32_t)b[1]<<8) | ((uint32_t)b[2]<<16) | ((uint32_t)b[3]<<24);
            if (!nvt_read(c, m->r_dlm_checksum, b, 4u)) c->crc_result[1] = (uint32_t)b[0] | ((uint32_t)b[1]<<8) | ((uint32_t)b[2]<<16) | ((uint32_t)b[3]<<24);
        }

        c->dl_stage = 8u;
        if (check_reset_state_at(c, map_nt36536_cascade.event_buf, 15u) == 0) {
            c->map = &map_nt36536_cascade;
            c->event_buf_addr = map_nt36536_cascade.event_buf;
            c->dl_rc = 0;
            return 0;
        }
        // Preserve primary 0x11C400 reset_state byte in dl_reset_state[0] before probing alt map
        uint8_t primary_rst = c->dl_reset_state[0];
        if (check_reset_state_at(c, map_nt36536_alt.event_buf, 5u) == 0) {
            c->map = &map_nt36536_alt;
            c->event_buf_addr = map_nt36536_alt.event_buf;
            c->dl_rc = 0;
            return 0;
        }
        c->dl_reset_state[0] = primary_rst;
        c->dl_rc = NVT_ERR_TIMEOUT;
    }
    return c->dl_rc ? c->dl_rc : NVT_ERR_TIMEOUT;
}

int nvt_get_fw_info_nt36536(struct nvt_chip *c, struct nvt_fw_info *info) {
    memset(info, 0, sizeof(*info));
    uint8_t b[18] = {0};
    for (unsigned retry = 0; retry < 10u; ++retry) {
        int r = nvt_read(c, c->event_buf_addr + EVENT_FWINFO, b, sizeof(b));
        if (r) return r;
        if ((uint8_t)(b[0] + b[1]) == 0xffu) {
            info->fw_ver           = b[0];
            info->x_num            = b[2];
            info->y_num            = b[3];
            info->abs_x_max        = (uint16_t)(((uint16_t)b[4] << 8) | b[5]);
            info->abs_y_max        = (uint16_t)(((uint16_t)b[6] << 8) | b[7]);
            info->pid              = (uint16_t)(((uint16_t)b[13] << 8) | b[12]);
            info->fw_type          = b[14];
            info->fw_eventbuf_prot = b[15];
            return 0;
        }
        delay_ms(c, 10u);
    }
    return NVT_ERR_TIMEOUT;
}

int nvt_read_coords_nt36536(struct nvt_chip *c, struct nvt_finger out[NVT_MAX_FINGERS],
                            unsigned *out_count, uint8_t raw[NVT_COORD_BUF_LEN]) {
    *out_count = 0;
    int r = nvt_read(c, c->event_buf_addr, raw, NVT_COORD_BUF_LEN);
    if (r) return r;
    // OPD2513 NT36536 high-resolution coordinate packet (6 bytes per finger, 10 fingers at raw[0..59]),
    // verified directly against stock oplus_bsp_tp_nt36536_noflash.ko (nvt_get_touch_points_high_reso):
    // byte 0: [7:3]=id (1..10), [2:0]=status (1=down, 2=move, 3=up, 5=palm, 6=hover)
    // byte 1..2: 16-bit big-endian X (0..23999, portrait short edge)
    // byte 3..4: 16-bit big-endian Y (0..33919, portrait long edge)
    // byte 5: touch area / pressure
    unsigned n = 0;
    for (unsigned i = 0; i < NVT_MAX_FINGERS; ++i) {
        const uint8_t *p = raw + i * 6u;
        uint8_t id = p[0] >> 3;
        uint8_t st = p[0] & 0x07u;
        if (id == 0u || id > NVT_MAX_FINGERS) continue;
        if (st == 1u || st == 2u) {
            struct nvt_finger *f = &out[n++];
            f->id       = id;
            f->active   = 1u;
            f->x        = (uint16_t)(((uint16_t)p[1] << 8) | p[2]);
            f->y        = (uint16_t)(((uint16_t)p[3] << 8) | p[4]);
            f->area     = p[5];
            f->pressure = p[5];
        }
    }
    *out_count = n;
    return 0;
}
