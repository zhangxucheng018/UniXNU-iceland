// SPDX-License-Identifier: Apache-2.0
// OnePlus Pad 3 Pro (OPD2513) Novatek NT36536 cascade host-download & coordinate protocol.
// Adapted cleanly from UniXNU-sheng/drivers/ShengNovatekTouch/NvtProtocol.h.
#ifndef ICELAND_NVT_PROTOCOL_H
#define ICELAND_NVT_PROTOCOL_H
#include <stdint.h>
#include <stddef.h>

#define NVT_TRANSFER_LEN    (63u * 1024u)
#define NVT_MAX_PARTITIONS  32u
#define NVT_READ_MAX        4096u
#define NVT_MAX_FINGERS     10u
#define NVT_COORD_BUF_LEN   65u

#define NVT_ERR_BUS         (-5)
#define NVT_ERR_PARAM       (-22)
#define NVT_ERR_FW          (-8)
#define NVT_ERR_CHIP        (-19)
#define NVT_ERR_TIMEOUT     (-110)

struct nvt_bus {
    void *ctx;
    int (*xfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len);
    void (*delay_ms)(void *ctx, unsigned ms);
};

struct nvt_map {
    const char *name;
    uint32_t event_buf;
    uint32_t boot_rdy;
    uint32_t tx_auto_copy_en;
    uint32_t spi_dma_tx_info;
    uint32_t ilm_des, ilm_length;
    uint32_t dlm_des, dlm_length;
    uint32_t g_ilm_checksum, g_dlm_checksum;
    uint32_t r_ilm_checksum, r_dlm_checksum;
    uint32_t bld_ilm_dlm_crc;
    uint32_t bld_spe_pups;
    uint32_t enb_casc_addr;
    uint8_t  enb_casc_mask;
    uint8_t  auto_copy_mode;   // 1 = 0x01, 2 = 0x56 (NT36536 cascade)
};

struct nvt_fw_partition {
    char name[12];
    uint32_t bin_addr, sram_addr, size, crc;
};

struct nvt_fw {
    const uint8_t *data;
    size_t size;
    unsigned count;
    int cascade_2nd_header;
    struct nvt_fw_partition part[NVT_MAX_PARTITIONS];
};

struct nvt_fw_info {
    uint8_t fw_ver, fw_type, fw_eventbuf_prot;
    uint8_t x_num, y_num;
    uint16_t abs_x_max, abs_y_max, pid;
};

struct nvt_finger {
    uint8_t id;
    uint8_t active;
    uint16_t x;
    uint16_t y;
    uint8_t area;
    uint8_t pressure;
};

struct nvt_chip {
    const struct nvt_bus *bus;
    uint8_t *scratch;   // >= NVT_TRANSFER_LEN + 8
    uint8_t *rxbuf;     // >= NVT_READ_MAX + 4
    const struct nvt_map *map;
    uint32_t chip_ver_trim;
    uint32_t swrst_sif;
    uint32_t bld_spe_pups;
    uint32_t event_buf_addr;
    int cascade;
    uint8_t id[6];
    unsigned dl_attempt, dl_stage, dl_polls;
    int dl_rc;
    uint8_t dl_wait_value;
    uint8_t dl_reset_state[5];
    uint8_t crc_flags;
    uint32_t crc_golden[2], crc_result[2];
};

uint32_t nvt_crc32_words(const uint8_t *data, size_t len, size_t avail);
int nvt_set_page(struct nvt_chip *c, uint32_t addr);
int nvt_write(struct nvt_chip *c, uint32_t addr, const uint8_t *data, size_t len);
int nvt_write_byte(struct nvt_chip *c, uint32_t addr, uint8_t value);
int nvt_read(struct nvt_chip *c, uint32_t addr, uint8_t *out, size_t len);

int nvt_fw_parse_nt36536(struct nvt_fw *fw, const uint8_t *data, size_t size);
int nvt_identify_nt36536(struct nvt_chip *c);
int nvt_download_firmware_nt36536(struct nvt_chip *c, const struct nvt_fw *fw);
int nvt_get_fw_info_nt36536(struct nvt_chip *c, struct nvt_fw_info *info);
int nvt_read_coords_nt36536(struct nvt_chip *c, struct nvt_finger out[NVT_MAX_FINGERS], unsigned *out_count, uint8_t raw[NVT_COORD_BUF_LEN]);

#endif
