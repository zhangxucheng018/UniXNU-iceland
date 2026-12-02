// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lookup of GPU resources in OPD2513's AOP command DB (aop_cmd_db_region@81c60000, 0x20000 bytes).
#ifndef ICELAND_CMD_DB_H
#define ICELAND_CMD_DB_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define ICD_BASE 0x81c60000ULL
#define ICD_BYTES 0x20000u
enum {ICD_GFX = 0, ICD_MX, ICD_CX, ICD_GMXC, ICD_SH0, ICD_MC0, ICD_ACV, ICD_CN0, ICD_RESOURCES};
struct icd_resource {
    uint32_t address;
    const uint8_t *aux;
    uint32_t aux_bytes;
};
struct icd_result {
    int status;
    uint32_t version, slaves, entries, found;
    struct icd_resource r[ICD_RESOURCES];
};
int icd_parse(const uint8_t *data, size_t bytes, struct icd_result *out);
unsigned icd_arc_levels(const struct icd_resource *r, uint16_t *levels, unsigned capacity);
#ifdef __cplusplus
}
#endif
#endif
