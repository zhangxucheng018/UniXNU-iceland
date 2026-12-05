// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only in-place ADSP split firmware loader from OPD2513 modem_a/modem_b FAT32 partition over UFS.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/errno.h>
#include "FatVolume.h"
#include "QcomMdt.h"

extern void *IOMalloc(size_t size);
extern void IOFree(void *address, size_t size);
extern void IOLog(const char *format, ...);

int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);

extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
extern void iceland_ufs_io_lock(void) __attribute__((weak_import));
extern void iceland_ufs_io_unlock(void) __attribute__((weak_import));

static int lockedPartFind(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
    if (iceland_ufs_io_lock) iceland_ufs_io_lock();
    int r = native_ufs_part_find(name, lun, first, blocks);
    if (iceland_ufs_io_unlock) iceland_ufs_io_unlock();
    return r;
}

static int lockedPartRead(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
    if (iceland_ufs_io_lock) iceland_ufs_io_lock();
    int r = native_ufs_part_read(lun, lba, blocks, dst);
    if (iceland_ufs_io_unlock) iceland_ufs_io_unlock();
    return r;
}

struct iceland_fw_part {
    uint32_t lun;
    uint64_t first;
    uint64_t cached;
    uint8_t  block[4096];
};

static struct iceland_fw_part *gPart = NULL;
static FatVolume *gVolume = NULL;

static int partRead(void *context, uint64_t offset, void *to, size_t length)
{
    struct iceland_fw_part *p = (struct iceland_fw_part *)context;
    uint8_t *out = (uint8_t *)to;
    while (length) {
        const uint64_t lba = offset / 4096ULL;
        const size_t within = (size_t)(offset % 4096ULL);
        if (!within && length >= 4096u) {
            const uint32_t n = (length / 4096u > 256u) ? 256u : (uint32_t)(length / 4096u);
            if (!lockedPartRead(p->lun, p->first + lba, n, out)) return EIO;
            out += (size_t)n * 4096u;
            offset += (uint64_t)n * 4096u;
            length -= (size_t)n * 4096u;
            continue;
        }
        if (p->cached != lba) {
            p->cached = UINT64_MAX;
            if (!lockedPartRead(p->lun, p->first + lba, 1u, p->block)) return EIO;
            p->cached = lba;
        }
        const size_t take = (4096u - within < length) ? (4096u - within) : length;
        memcpy(out, p->block + within, take);
        out += take;
        offset += take;
        length -= take;
    }
    return 0;
}

static int mountModem(void)
{
    static const char *const names[2] = { "modem_a", "modem_b" };
    if (gVolume) return 0;
    struct iceland_fw_part *p = (struct iceland_fw_part *)IOMalloc(sizeof(*p));
    FatVolume *v = (FatVolume *)IOMalloc(sizeof(*v));
    if (!p || !v) {
        if (p) IOFree(p, sizeof(*p));
        if (v) IOFree(v, sizeof(*v));
        return ENOMEM;
    }
    memset(p, 0, sizeof(*p));
    memset(v, 0, sizeof(*v));
    int rc = ENOENT;
    for (unsigned i = 0; i < 2u && rc; ++i) {
        uint64_t blocks = 0;
        if (!lockedPartFind(names[i], &p->lun, &p->first, &blocks)) {
            rc = ENXIO;
            continue;
        }
        p->cached = UINT64_MAX;
        rc = fat_mount(v, blocks * 4096ULL, partRead, p) ? EFTYPE : 0;
        IOLog("iceland-adsp: modem FAT mount %s lun=%u first=%llu blks=%llu rc=%d\n",
              names[i], p->lun, (unsigned long long)p->first, (unsigned long long)blocks, rc);
    }
    if (rc) {
        IOFree(p, sizeof(*p));
        IOFree(v, sizeof(*v));
        return rc;
    }
    gPart = p;
    gVolume = v;
    return 0;
}

struct iceland_modem_image {
    QcomMdtSplit split;
    FatFile      piece[QCOM_MDT_MAX_SEGMENTS];
};

static int pieceRead(void *context, unsigned piece, uint64_t offset, void *to, size_t length)
{
    struct iceland_modem_image *m = (struct iceland_modem_image *)context;
    return fat_read(gVolume, &m->piece[piece], offset, to, length);
}

struct iceland_fw_handle {
    vnode_t vnode;
    struct iceland_modem_image *modem;
    int has_raw;
    FatFile raw;
};

static int openModem(const char *name, struct iceland_modem_image **outImg, uint64_t *size)
{
    int rc = mountModem();
    if (rc) return rc;
    struct iceland_modem_image *m = (struct iceland_modem_image *)IOMalloc(sizeof(*m));
    if (!m) return ENOMEM;
    memset(m, 0, sizeof(*m));

    char fpath[48];
    snprintf(fpath, sizeof(fpath), "image/%s.b00", name);
    FatFile headers;
    rc = fat_open(gVolume, fpath, &headers);
    if (rc == FatNotFound) rc = ENOENT;
    else if (rc) rc = EIO;
    else if (headers.size < 52u || headers.size > 64u * 1024u) rc = EFTYPE;

    uint8_t *bytes = (!rc) ? (uint8_t *)IOMalloc(headers.size) : NULL;
    if (!rc && !bytes) rc = ENOMEM;
    if (!rc && fat_read(gVolume, &headers, 0, bytes, headers.size)) rc = EIO;
    if (!rc && qcom_mdt_split(&m->split, bytes, headers.size)) rc = EFTYPE;
    if (bytes) IOFree(bytes, headers.size);

    for (unsigned i = 0; !rc && i < m->split.count; ++i) {
        if (!m->split.piece[i].size) continue;
        snprintf(fpath, sizeof(fpath), "image/%s.b%02u", name, i);
        if (fat_open(gVolume, fpath, &m->piece[i])) rc = ENOENT;
        else if (m->piece[i].size < m->split.piece[i].size) rc = EFTYPE;
    }
    if (rc) {
        IOFree(m, sizeof(*m));
        return rc;
    }
    *outImg = m;
    *size = m->split.size;
    return 0;
}

int sheng_fw_open(const char *path, void **handle, uint64_t *size)
{
    if (!path || !handle || !size) return EINVAL;
    struct iceland_fw_handle *fw = (struct iceland_fw_handle *)IOMalloc(sizeof(*fw));
    if (!fw) return ENOMEM;
    memset(fw, 0, sizeof(*fw));
    int error = 0;
    if (strncmp(path, "modem:", 6u) == 0) {
        error = openModem(path + 6, &fw->modem, size);
    } else if (strncmp(path, "modemraw:", 9u) == 0) {
        error = mountModem();
        if (!error) {
            int frc = fat_open(gVolume, path + 9, &fw->raw);
            if (frc == FatNotFound) error = ENOENT;
            else if (frc) error = EIO;
            else {
                fw->has_raw = 1;
                *size = fw->raw.size;
            }
        }
    } else {
        vfs_context_t ctx = vfs_context_kernel();
        struct vnode_attr va;
        error = vnode_open(path, FREAD, 0, 0, &fw->vnode, ctx);
        if (!error) {
            VATTR_INIT(&va);
            VATTR_WANTED(&va, va_data_size);
            if ((error = vnode_getattr(fw->vnode, &va, ctx)) || !VATTR_IS_SUPPORTED(&va, va_data_size) || !va.va_data_size) {
                vnode_close(fw->vnode, FREAD, ctx);
                fw->vnode = NULLVP;
                if (!error) error = EFTYPE;
            } else {
                *size = va.va_data_size;
            }
        }
    }
    if (error) {
        IOFree(fw, sizeof(*fw));
        return error;
    }
    *handle = fw;
    return 0;
}

int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length)
{
    struct iceland_fw_handle *fw = (struct iceland_fw_handle *)handle;
    if (!fw) return EINVAL;
    if (fw->modem) return qcom_mdt_split_read(&fw->modem->split, pieceRead, fw->modem, offset, to, length) ? EIO : 0;
    if (fw->has_raw) return fat_read(gVolume, &fw->raw, offset, to, length) ? EIO : 0;
    vfs_context_t ctx = vfs_context_kernel();
    uint8_t *out = (uint8_t *)to;
    while (length) {
        const int want = (length > (1u << 30)) ? (1 << 30) : (int)length;
        int resid = want;
        const int error = vn_rdwr(UIO_READ, fw->vnode, (caddr_t)out, want, (off_t)offset, UIO_SYSSPACE, IO_NOAUTH,
                                  vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (error) return error;
        if (resid == want) return EIO;
        out += (size_t)(want - resid);
        offset += (uint64_t)(want - resid);
        length -= (size_t)(want - resid);
    }
    return 0;
}

void sheng_fw_close(void *handle)
{
    struct iceland_fw_handle *fw = (struct iceland_fw_handle *)handle;
    if (!fw) return;
    if (fw->modem) IOFree(fw->modem, sizeof(struct iceland_modem_image));
    if (fw->vnode) vnode_close(fw->vnode, FREAD, vfs_context_kernel());
    IOFree(fw, sizeof(*fw));
}
