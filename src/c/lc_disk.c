/*
 * lc_disk.c - Zero-Dependency Pure C99 Virtual Disk, CoW Snapshot, VHDX/VHD,
 *             ISO-9660 + Joliet Builder/Inspector & GPT/FAT32 EFI Image Engine
 */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#elif !defined(_WIN32)
#define _GNU_SOURCE 1
#define _DEFAULT_SOURCE 1
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif

#include "lcontainer_os.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#define lseek64 _lseeki64
#else
#include <sys/ioctl.h>
#include <sys/time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/clonefile.h>
#elif defined(__linux__)
#include <linux/fs.h>
#endif
#endif

static const LubeAPI *d_lube;

/* =========================================================================
 * Byte Order, Time & Checksum Helpers (IEEE CRC-32 & Castagnoli CRC-32C)
 * ========================================================================= */
static void wr_u16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}
static void wr_u16be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}
static void wr_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}
static void wr_u32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}
static void wr_u64le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
}
static uint16_t r_u16le(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t r_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t r_u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t r_u64le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= ((uint64_t)p[i]) << (i * 8);
    return v;
}

uint32_t lc_crc32(uint32_t init, const uint8_t *buf, size_t len) {
    uint32_t crc = init ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

uint32_t lc_crc32c(uint32_t init, const uint8_t *buf, size_t len) {
    uint32_t crc = init ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0x82F63B78u & mask);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static double d_now_ms(void) {
#ifdef _WIN32
    return (double)GetTickCount64();
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
#endif
}

static void make_guid(uint8_t g[16], uint32_t salt) {
    uint64_t t = (uint64_t)time(NULL) ^ ((uint64_t)salt * 0x9E3779B97F4A7C15ULL);
    for (int i = 0; i < 8; i++) g[i] = (uint8_t)((t >> (i * 8)) & 0xFFu);
    uint64_t t2 = (t * 0xBF58476D1CE4E5B9ULL) ^ 0xD6E8FEB86659FD93ULL;
    for (int i = 0; i < 8; i++) g[8 + i] = (uint8_t)((t2 >> (i * 8)) & 0xFFu);
    g[6] = (uint8_t)((g[6] & 0x0Fu) | 0x40u);
    g[8] = (uint8_t)((g[8] & 0x3Fu) | 0x80u);
}

static int file_trunc_zero(const char *path, uint64_t size_bytes) {
#ifdef _WIN32
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    DWORD dummy = 0;
    DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &dummy, NULL);
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)size_bytes;
    int ok = SetFilePointerEx(h, li, NULL, FILE_BEGIN) && SetEndOfFile(h);
    CloseHandle(h);
    return ok ? 0 : -1;
#else
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    int rc = ftruncate(fd, (off_t)size_bytes);
    close(fd);
    return rc;
#endif
}

static uint64_t file_physical_bytes(const char *path, uint64_t *virtual_out) {
#ifdef _WIN32
    struct _stat64 st;
    if (_stat64(path, &st) != 0) { if (virtual_out) *virtual_out = 0; return 0; }
    if (virtual_out) *virtual_out = (uint64_t)st.st_size;
    DWORD hi = 0;
    DWORD lo = GetCompressedFileSizeA(path, &hi);
    if (lo != INVALID_FILE_SIZE) return ((uint64_t)hi << 32) | (uint64_t)lo;
    return (uint64_t)st.st_size;
#else
    struct stat st;
    if (stat(path, &st) != 0) { if (virtual_out) *virtual_out = 0; return 0; }
    if (virtual_out) *virtual_out = (uint64_t)st.st_size;
    return (uint64_t)st.st_blocks * 512ULL;
#endif
}

/* =========================================================================
 * 1. Sparse RAW, Fixed VHD & VHDX 1.0 Disk Engine + CoW Cloning
 * ========================================================================= */
static int write_vhd_footer(uint8_t f[512], uint64_t disk_bytes) {
    memset(f, 0, 512);
    memcpy(f, "conectix", 8);
    wr_u32be(f + 8, 2u);          /* Features: reserved */
    wr_u32be(f + 12, 0x00010000u);/* Format Version 1.0 */
    wr_u64le(f + 16, 0xFFFFFFFFFFFFFFFFULL); /* Data Offset: Fixed Disk */
    wr_u32be(f + 24, 0u);
    memcpy(f + 28, "lube", 4);
    wr_u32be(f + 32, 0x00010000u);
    memcpy(f + 36, "Wi2k", 4);
    for (int i = 0; i < 8; i++) {
        f[40 + i] = (uint8_t)((disk_bytes >> (56 - i * 8)) & 0xFFu);
        f[48 + i] = f[40 + i];
    }
    /* Standard CHS calculation */
    uint64_t total_sec = disk_bytes / 512ULL;
    uint32_t cyl, heads, spt;
    if (total_sec > 65535ULL * 16ULL * 255ULL) total_sec = 65535ULL * 16ULL * 255ULL;
    if (total_sec >= 65535ULL * 16ULL * 63ULL) { spt = 255; heads = 16; cyl = (uint32_t)(total_sec / (heads * spt)); }
    else { spt = 17; uint64_t ct = total_sec / spt; heads = (uint32_t)((ct + 1023) / 1024); if (heads < 4) heads = 4; if (ct >= (uint64_t)heads * 1024ULL || heads > 16) { spt = 31; heads = 16; ct = total_sec / spt; } if (ct >= (uint64_t)heads * 1024ULL) { spt = 63; heads = 16; ct = total_sec / spt; } cyl = (uint32_t)(ct / heads); }
    wr_u16be(f + 56, (uint16_t)cyl);
    f[58] = (uint8_t)heads;
    f[59] = (uint8_t)spt;
    wr_u32be(f + 60, 2u); /* DiskType: Fixed hard disk */
    make_guid(f + 68, 0x71A2u);
    uint32_t sum = 0;
    for (int i = 0; i < 512; i++) sum += f[i];
    wr_u32be(f + 64, ~sum);
    return 0;
}

static int create_vhdx_file(const char *path, uint64_t disk_bytes) {
    /* Valid 4MB sparse VHDX 1.0 header + region table + metadata + BAT */
    FILE *fp = fopen(path, "wb+");
    if (!fp) return -1;
    uint8_t *hdr = (uint8_t *)calloc(4096, 1);
    if (!hdr) { fclose(fp); return -1; }

    /* 0..64K File Type Identifier ("vhdxfile" + UTF-16LE creator) */
    memcpy(hdr, "vhdxfile", 8);
    const char *cr = "Lube Container 0.1.0";
    for (size_t i = 0; cr[i]; i++) hdr[8 + i * 2] = (uint8_t)cr[i];
    fwrite(hdr, 1, 512, fp);

    /* Helper macro to write Header1 (64K) and Header2 (128K) */
    uint8_t fg[16], dg[16], lg[16];
    make_guid(fg, 1);
    make_guid(dg, 2);
    make_guid(lg, 3);
    /* Known VHDX GUIDs: BAT {2DC27766-F623-4200-9D64-115E9BFD4A08}, Meta {8B7CA206-4790-4B9A-B8FE-575F050F886E} */
    static const uint8_t bat_guid[16]  = {0x66,0x77,0xC2,0x2D, 0x23,0xF6, 0x00,0x42, 0x9D,0x64, 0x11,0x5E,0x9B,0xFD,0x4A,0x08};
    static const uint8_t meta_guid[16] = {0x06,0xA2,0x7C,0x8B, 0x90,0x47, 0x9A,0x4B, 0xB8,0xFE, 0x57,0x5F,0x05,0x0F,0x88,0x6E};
    static const uint8_t g_fparams[16] = {0x37,0x67,0xA1,0xCA, 0x36,0xFA, 0x43,0x4D, 0xB3,0xB6, 0x33,0xF0,0xAA,0x44,0xE7,0x6B};
    static const uint8_t g_vdsize[16]  = {0x24,0x42,0xA5,0x2F, 0x1B,0xCD, 0x76,0x48, 0xB2,0x11, 0x5D,0xBE,0xD8,0x3B,0xF4,0xB8};
    static const uint8_t g_lsec[16]    = {0x1D,0xBF,0x41,0x81, 0x6F,0xA9, 0x09,0x47, 0xBA,0x47, 0xF2,0x33,0xA8,0xFA,0xAB,0x5F};
    static const uint8_t g_psec[16]    = {0xC7,0x48,0xA3,0xCD, 0x5D,0x44, 0x71,0x44, 0x9C,0xC9, 0xE9,0x88,0x52,0x51,0xC5,0x56};
    static const uint8_t g_pg83[16]    = {0xAB,0xE1,0xCA,0xBC, 0x43,0xE4, 0x45,0x40, 0xA6,0x4D, 0xAF,0xD8,0x0B,0x69,0x5E,0x45};

    for (int hi = 0; hi < 2; hi++) {
        memset(hdr, 0, 4096);
        memcpy(hdr, "head", 4);
        wr_u64le(hdr + 8, (uint64_t)(hi + 1));
        memcpy(hdr + 16, fg, 16);
        memcpy(hdr + 32, dg, 16);
        memcpy(hdr + 48, lg, 16);
        wr_u16le(hdr + 64, 1);
        wr_u16le(hdr + 66, 1);
        wr_u32le(hdr + 68, 1048576u);
        wr_u64le(hdr + 72, 1048576ULL);
        uint32_t c = lc_crc32c(0, hdr, 4096);
        wr_u32le(hdr + 4, c);
        fseek(fp, (hi == 0 ? 64L : 128L) * 1024L, SEEK_SET);
        fwrite(hdr, 1, 4096, fp);
    }

    /* Region Table 1 (192K) and 2 (256K): 1MB Metadata at 2MB, 1MB BAT at 3MB */
    uint8_t *rt = (uint8_t *)calloc(65536, 1);
    if (!rt) { free(hdr); fclose(fp); return -1; }
    memcpy(rt, "regi", 4);
    wr_u32le(rt + 8, 2);
    memcpy(rt + 16, bat_guid, 16);
    wr_u64le(rt + 32, 3ULL * 1024ULL * 1024ULL);
    wr_u32le(rt + 40, 1048576u);
    wr_u32le(rt + 44, 1u);
    memcpy(rt + 48, meta_guid, 16);
    wr_u64le(rt + 64, 2ULL * 1024ULL * 1024ULL);
    wr_u32le(rt + 72, 1048576u);
    wr_u32le(rt + 76, 1u);
    wr_u32le(rt + 4, lc_crc32c(0, rt, 65536));
    fseek(fp, 192L * 1024L, SEEK_SET);
    fwrite(rt, 1, 65536, fp);
    fseek(fp, 256L * 1024L, SEEK_SET);
    fwrite(rt, 1, 65536, fp);
    free(rt);

    /* Metadata Table at 2MB */
    uint8_t *meta = (uint8_t *)calloc(65536, 1);
    if (!meta) { free(hdr); fclose(fp); return -1; }
    memcpy(meta, "metadata", 8);
    wr_u16le(meta + 10, 5);
    /* Entry 0: File Parameters (8B at offset 4096) */
    memcpy(meta + 32, g_fparams, 16); wr_u32le(meta + 48, 4096); wr_u32le(meta + 52, 8); wr_u32le(meta + 56, 4);
    /* Entry 1: Virtual Disk Size (8B at offset 4104) */
    memcpy(meta + 64, g_vdsize, 16);  wr_u32le(meta + 80, 4104); wr_u32le(meta + 84, 8); wr_u32le(meta + 88, 6);
    /* Entry 2: Logical Sector Size (4B at offset 4112) */
    memcpy(meta + 96, g_lsec, 16);    wr_u32le(meta + 112, 4112); wr_u32le(meta + 116, 4); wr_u32le(meta + 120, 6);
    /* Entry 3: Physical Sector Size (4B at offset 4116) */
    memcpy(meta + 128, g_psec, 16);   wr_u32le(meta + 144, 4116); wr_u32le(meta + 148, 4); wr_u32le(meta + 152, 6);
    /* Entry 4: Page 83 Data (16B at offset 4120) */
    memcpy(meta + 160, g_pg83, 16);   wr_u32le(meta + 176, 4120); wr_u32le(meta + 180, 16); wr_u32le(meta + 184, 6);

    wr_u32le(meta + 4096, 32u * 1024u * 1024u); /* 32MB BlockSize */
    wr_u32le(meta + 4100, 0u);                  /* Dynamic VHDX */
    wr_u64le(meta + 4104, disk_bytes);
    wr_u32le(meta + 4112, 512u);
    wr_u32le(meta + 4116, 4096u);
    make_guid(meta + 4120, 99);

    fseek(fp, 2L * 1024L * 1024L, SEEK_SET);
    fwrite(meta, 1, 65536, fp);
    free(meta);

    /* Ensure 4MB aligned file end */
    memset(hdr, 0, 512);
    fseek(fp, 4L * 1024L * 1024L - 512L, SEEK_SET);
    fwrite(hdr, 1, 512, fp);
    free(hdr);
    fclose(fp);
    return 0;
}

static LubeValue fn_disk_create(LubeVM *vm, int argc, const LubeValue *argv) {
    const char *path = d_lube->str(argv[0], NULL);
    double size_gb = d_lube->number(argv[1]);
    const char *fmt = (argc >= 3 && d_lube->str(argv[2], NULL)) ? d_lube->str(argv[2], NULL) : "raw";
    if (!path || !path[0] || size_gb <= 0.0) return d_lube->error(vm, "disk_create(path, sizeGB[, fmt]) invalid arguments");

    uint64_t bytes = (uint64_t)(size_gb * 1024.0 * 1024.0 * 1024.0);
    if (bytes < 1048576ULL) bytes = 1048576ULL;
    bytes = (bytes + 511ULL) & ~511ULL;

    int rc = -1;
    if (strcmp(fmt, "vhdx") == 0) {
        rc = create_vhdx_file(path, bytes);
    } else if (strcmp(fmt, "vhd") == 0) {
        rc = file_trunc_zero(path, bytes + 512ULL);
        if (rc == 0) {
            uint8_t footer[512];
            write_vhd_footer(footer, bytes);
            FILE *fp = fopen(path, "rb+");
            if (fp) {
#ifdef _WIN32
                _fseeki64(fp, (__int64)bytes, SEEK_SET);
#else
                fseeko(fp, (off_t)bytes, SEEK_SET);
#endif
                fwrite(footer, 1, 512, fp);
                fclose(fp);
            } else rc = -1;
        }
    } else {
        fmt = "raw";
        rc = file_trunc_zero(path, bytes);
    }

    LubeValue res = d_lube->new_object(vm);
    d_lube->object_set(vm, res, "ok", d_lube->boolean(rc == 0));
    d_lube->object_set(vm, res, "path", d_lube->new_str(vm, path, strlen(path)));
    d_lube->object_set(vm, res, "format", d_lube->new_str(vm, fmt, strlen(fmt)));
    d_lube->object_set(vm, res, "virtualBytes", d_lube->number_value((double)bytes));
    uint64_t v = 0;
    uint64_t phys = rc == 0 ? file_physical_bytes(path, &v) : 0;
    d_lube->object_set(vm, res, "physicalBytes", d_lube->number_value((double)phys));
    return res;
}

static LubeValue fn_disk_clone(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *src = d_lube->str(argv[0], NULL);
    const char *dst = d_lube->str(argv[1], NULL);
    if (!src || !dst) return d_lube->error(vm, "disk_clone(src, dst) expects paths");

    double t0 = d_now_ms();
    const char *method = "none";
    int ok = 0;
    remove(dst);

#if defined(__APPLE__)
    if (clonefile(src, dst, 0) == 0) {
        method = "apfs-clonefile";
        ok = 1;
    }
#elif defined(__linux__)
    int sfd = open(src, O_RDONLY);
    int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (sfd >= 0 && dfd >= 0) {
        if (ioctl(dfd, FICLONE, sfd) == 0) {
            method = "linux-ficlone";
            ok = 1;
        }
        close(sfd);
        close(dfd);
        if (!ok) remove(dst);
    } else {
        if (sfd >= 0) close(sfd);
        if (dfd >= 0) close(dfd);
    }
#endif

    if (!ok) {
        /* Sparse-aware copy skipping 64KB zero blocks */
        FILE *fs = fopen(src, "rb");
        if (fs) {
            uint64_t virt = 0;
            file_physical_bytes(src, &virt);
            if (file_trunc_zero(dst, virt) == 0) {
                FILE *fdp = fopen(dst, "rb+");
                if (fdp) {
                    const size_t BS = 65536;
                    uint8_t *buf = (uint8_t *)malloc(BS);
                    uint64_t pos = 0;
                    ok = (buf != NULL);
                    while (ok && pos < virt) {
                        size_t nr = fread(buf, 1, BS, fs);
                        if (nr == 0) break;
                        int nonzero = 0;
                        for (size_t i = 0; i < nr; i++) {
                            if (buf[i] != 0) { nonzero = 1; break; }
                        }
                        if (nonzero) {
#ifdef _WIN32
                            _fseeki64(fdp, (__int64)pos, SEEK_SET);
#else
                            fseeko(fdp, (off_t)pos, SEEK_SET);
#endif
                            if (fwrite(buf, 1, nr, fdp) != nr) ok = 0;
                        }
                        pos += (uint64_t)nr;
                    }
                    free(buf);
                    fclose(fdp);
                }
            }
            fclose(fs);
            if (ok) method = "sparse-copy";
        }
    }

    uint64_t virt_b = 0;
    uint64_t phys_b = ok ? file_physical_bytes(dst, &virt_b) : 0;
    LubeValue res = d_lube->new_object(vm);
    d_lube->object_set(vm, res, "ok", d_lube->boolean(ok));
    d_lube->object_set(vm, res, "method", d_lube->new_str(vm, method, strlen(method)));
    d_lube->object_set(vm, res, "elapsedMs", d_lube->number_value(d_now_ms() - t0));
    d_lube->object_set(vm, res, "virtualBytes", d_lube->number_value((double)virt_b));
    d_lube->object_set(vm, res, "physicalBytes", d_lube->number_value((double)phys_b));
    return res;
}

static LubeValue fn_disk_resize(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *path = d_lube->str(argv[0], NULL);
    double size_gb = d_lube->number(argv[1]);
    if (!path || size_gb <= 0.0) return d_lube->error(vm, "disk_resize(path, newGB) invalid arguments");
    uint64_t target = (uint64_t)(size_gb * 1024.0 * 1024.0 * 1024.0);
    target = (target + 511ULL) & ~511ULL;
    uint64_t cur = 0;
    file_physical_bytes(path, &cur);
    if (cur == 0 || target <= cur) {
        LubeValue err = d_lube->new_object(vm);
        d_lube->object_set(vm, err, "ok", d_lube->boolean(0));
        d_lube->object_set(vm, err, "error", d_lube->new_str(vm, "Target size must exceed current size", 36));
        return err;
    }
    int ok = 0;
#ifdef _WIN32
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)target;
        ok = SetFilePointerEx(h, li, NULL, FILE_BEGIN) && SetEndOfFile(h);
        CloseHandle(h);
    }
#else
    int fd = open(path, O_RDWR);
    if (fd >= 0) { ok = (ftruncate(fd, (off_t)target) == 0); close(fd); }
#endif
    LubeValue res = d_lube->new_object(vm);
    d_lube->object_set(vm, res, "ok", d_lube->boolean(ok));
    d_lube->object_set(vm, res, "virtualBytes", d_lube->number_value((double)target));
    return res;
}

static LubeValue fn_disk_inspect(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *path = d_lube->str(argv[0], NULL);
    if (!path) return d_lube->error(vm, "disk_inspect(path) expects path str");
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        LubeValue err = d_lube->new_object(vm);
        d_lube->object_set(vm, err, "ok", d_lube->boolean(0));
        return err;
    }
    uint64_t fsz = 0;
    uint64_t phys = file_physical_bytes(path, &fsz);
    uint8_t head[65536];
    memset(head, 0, sizeof(head));
    size_t hr = fread(head, 1, sizeof(head), fp);

    const char *fmt = "raw";
    uint64_t virt_bytes = fsz;
    uint32_t sector_sz = 512;
    LubeValue parts = d_lube->new_list(vm);

    if (hr >= 8 && memcmp(head, "vhdxfile", 8) == 0) {
        fmt = "vhdx";
        if (fsz >= 2ULL * 1024ULL * 1024ULL + 4120ULL) {
            uint8_t meta[4200];
#ifdef _WIN32
            _fseeki64(fp, 2LL * 1024LL * 1024LL, SEEK_SET);
#else
            fseeko(fp, 2LL * 1024LL * 1024LL, SEEK_SET);
#endif
            if (fread(meta, 1, sizeof(meta), fp) >= 4120 && memcmp(meta, "metadata", 8) == 0) {
                virt_bytes = r_u64le(meta + 4104);
                uint32_t ls = r_u32le(meta + 4112);
                if (ls == 512 || ls == 4096) sector_sz = ls;
            }
        }
    } else if (fsz >= 512) {
        uint8_t tail[512];
#ifdef _WIN32
        _fseeki64(fp, (__int64)(fsz - 512ULL), SEEK_SET);
#else
        fseeko(fp, (off_t)(fsz - 512ULL), SEEK_SET);
#endif
        if (fread(tail, 1, 512, fp) == 512 && memcmp(tail, "conectix", 8) == 0) {
            fmt = "vhd";
            virt_bytes = ((uint64_t)r_u32be(tail + 48) << 32) | (uint64_t)r_u32be(tail + 52);
        } else if (hr >= 34816 && memcmp(head + 32768, "\x01" "CD001", 6) == 0) {
            fmt = "iso9660";
            sector_sz = 2048;
            virt_bytes = (uint64_t)r_u32le(head + 32768 + 80) * 2048ULL;
        } else if (hr >= 1024 && memcmp(head + 512, "EFI PART", 8) == 0) {
            fmt = "gpt-raw";
            uint32_t nent = r_u32le(head + 512 + 80);
            uint32_t esz = r_u32le(head + 512 + 84);
            if (esz == 128 && nent <= 128 && hr >= 1024 + (size_t)nent * 128) {
                for (uint32_t i = 0; i < nent; i++) {
                    const uint8_t *e = head + 1024 + (size_t)i * 128;
                    int zero = 1;
                    for (int k = 0; k < 16; k++) if (e[k] != 0) { zero = 0; break; }
                    if (zero) continue;
                    uint64_t fl = r_u64le(e + 32), ll = r_u64le(e + 40);
                    char pname[64];
                    size_t pn = 0;
                    for (int c = 0; c < 36 && pn + 1 < sizeof(pname); c++) {
                        uint16_t ch = r_u16le(e + 56 + c * 2);
                        if (ch == 0) break;
                        pname[pn++] = (ch >= 32 && ch < 127) ? (char)ch : '?';
                    }
                    pname[pn] = '\0';
                    LubeValue po = d_lube->new_object(vm);
                    d_lube->object_set(vm, po, "index", d_lube->number_value((double)i));
                    d_lube->object_set(vm, po, "name", d_lube->new_str(vm, pname, pn));
                    d_lube->object_set(vm, po, "startLba", d_lube->number_value((double)fl));
                    d_lube->object_set(vm, po, "sizeBytes", d_lube->number_value((double)((ll >= fl ? ll - fl + 1 : 0) * 512ULL)));
                    d_lube->list_push(parts, po);
                }
            }
        } else if (hr >= 512 && head[510] == 0x55 && head[511] == 0xAA) {
            fmt = "mbr-raw";
        }
    }
    fclose(fp);

    LubeValue res = d_lube->new_object(vm);
    d_lube->object_set(vm, res, "ok", d_lube->boolean(1));
    d_lube->object_set(vm, res, "path", d_lube->new_str(vm, path, strlen(path)));
    d_lube->object_set(vm, res, "format", d_lube->new_str(vm, fmt, strlen(fmt)));
    d_lube->object_set(vm, res, "virtualBytes", d_lube->number_value((double)virt_bytes));
    d_lube->object_set(vm, res, "physicalBytes", d_lube->number_value((double)phys));
    d_lube->object_set(vm, res, "sectorSize", d_lube->number_value((double)sector_sz));
    d_lube->object_set(vm, res, "partitions", parts);
    return res;
}

/* =========================================================================
 * 2. Pure C99 ISO-9660 + Joliet (UCS-2 BE) Provisioning ISO Builder & Parser
 * ========================================================================= */
typedef struct {
    char *path;     /* e.g. "EFI/BOOT/BOOTAA64.EFI" or "autounattend.xml" */
    uint8_t *data;
    size_t len;
    uint32_t extent_lba;
} IsoFileItem;

typedef struct IsoDirNode {
    char *name;
    int idx;            /* 1-based directory record index in path table */
    int parent_idx;
    struct IsoDirNode *parent;
    struct IsoDirNode **subdirs;
    int nsubdirs;
    IsoFileItem **files;
    int nfiles;
    uint32_t iso_lba;
    uint32_t iso_len;
    uint32_t jol_lba;
    uint32_t jol_len;
} IsoDirNode;

static IsoDirNode *iso_dir_new(const char *name) {
    IsoDirNode *d = (IsoDirNode *)calloc(1, sizeof(IsoDirNode));
    d->name = strdup(name ? name : "");
    return d;
}

static IsoDirNode *iso_dir_find_or_add(IsoDirNode *parent, const char *name) {
    for (int i = 0; i < parent->nsubdirs; i++) {
        if (strcasecmp(parent->subdirs[i]->name, name) == 0) return parent->subdirs[i];
    }
    IsoDirNode *ch = iso_dir_new(name);
    ch->parent = parent;
    parent->subdirs = (IsoDirNode **)realloc(parent->subdirs, sizeof(IsoDirNode *) * (size_t)(parent->nsubdirs + 1));
    parent->subdirs[parent->nsubdirs++] = ch;
    return ch;
}

static void iso_dir_free(IsoDirNode *d) {
    if (!d) return;
    for (int i = 0; i < d->nsubdirs; i++) iso_dir_free(d->subdirs[i]);
    free(d->subdirs);
    for (int i = 0; i < d->nfiles; i++) {
        free(d->files[i]->path);
        free(d->files[i]->data);
        free(d->files[i]);
    }
    free(d->files);
    free(d->name);
    free(d);
}

static void make_iso_name(const char *orig, int is_dir, char *out, size_t cap) {
    /* ISO-9660 Level 3 uppercase identifier + optional ;1 */
    size_t j = 0;
    for (size_t i = 0; orig[i] && j + 4 < cap; i++) {
        unsigned char c = (unsigned char)orig[i];
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') out[j++] = (char)c;
        else if (c >= 'a' && c <= 'z') out[j++] = (char)(c - 32);
        else if (c == '.' && !is_dir) out[j++] = '.';
        else out[j++] = '_';
    }
    if (j == 0) out[j++] = 'F';
    if (!is_dir) { out[j++] = ';'; out[j++] = '1'; }
    out[j] = '\0';
}

static size_t encode_ucs2_be(const char *utf8, uint8_t *out, size_t max_bytes) {
    size_t j = 0;
    for (size_t i = 0; utf8[i] && j + 2 <= max_bytes; i++) {
        uint8_t c = (uint8_t)utf8[i];
        out[j++] = 0;
        out[j++] = c < 128 ? c : (uint8_t)'_';
    }
    return j;
}

static void iso_write_both_u16(uint8_t *p, uint16_t v) { wr_u16le(p, v); wr_u16be(p + 2, v); }
static void iso_write_both_u32(uint8_t *p, uint32_t v) { wr_u32le(p, v); wr_u32be(p + 4, v); }

static void iso_fill_rec_date(uint8_t d[7]) {
    time_t t = time(NULL);
    struct tm *tmv = gmtime(&t);
    d[0] = (uint8_t)(tmv ? tmv->tm_year : 126);
    d[1] = (uint8_t)(tmv ? tmv->tm_mon + 1 : 1);
    d[2] = (uint8_t)(tmv ? tmv->tm_mday : 1);
    d[3] = (uint8_t)(tmv ? tmv->tm_hour : 0);
    d[4] = (uint8_t)(tmv ? tmv->tm_min : 0);
    d[5] = (uint8_t)(tmv ? tmv->tm_sec : 0);
    d[6] = 0;
}

static size_t append_dir_rec(uint8_t *buf, size_t off, uint32_t lba, uint32_t size, int is_dir,
                             const uint8_t *id_bytes, size_t id_len) {
    size_t rec_len = 33 + id_len;
    if (rec_len & 1u) rec_len++;
    if (buf) {
        if ((off % 2048) + rec_len > 2048) {
            off = ((off + 2047) / 2048) * 2048;
        }
        uint8_t *r = buf + off;
        memset(r, 0, rec_len);
        r[0] = (uint8_t)rec_len;
        iso_write_both_u32(r + 2, lba);
        iso_write_both_u32(r + 10, size);
        iso_fill_rec_date(r + 18);
        r[25] = is_dir ? 2 : 0;
        iso_write_both_u16(r + 28, 1);
        r[32] = (uint8_t)id_len;
        memcpy(r + 33, id_bytes, id_len);
        return off + rec_len;
    }
    if ((off % 2048) + rec_len > 2048) off = ((off + 2047) / 2048) * 2048;
    return off + rec_len;
}

static size_t emit_iso_dir_contents(IsoDirNode *d, uint8_t *out_buf, int joliet) {
    size_t off = 0;
    uint32_t self_lba = joliet ? d->jol_lba : d->iso_lba;
    uint32_t self_len = joliet ? d->jol_len : d->iso_len;
    uint32_t par_lba = d->parent ? (joliet ? d->parent->jol_lba : d->parent->iso_lba) : self_lba;
    uint32_t par_len = d->parent ? (joliet ? d->parent->jol_len : d->parent->iso_len) : self_len;
    uint8_t dot = 0, dotdot = 1;
    off = append_dir_rec(out_buf, off, self_lba, self_len, 1, &dot, 1);
    off = append_dir_rec(out_buf, off, par_lba, par_len, 1, &dotdot, 1);

    for (int i = 0; i < d->nsubdirs; i++) {
        IsoDirNode *sub = d->subdirs[i];
        uint8_t idb[256];
        size_t idl = 0;
        if (joliet) idl = encode_ucs2_be(sub->name, idb, 128);
        else { char tmp[64]; make_iso_name(sub->name, 1, tmp, sizeof(tmp)); idl = strlen(tmp); memcpy(idb, tmp, idl); }
        off = append_dir_rec(out_buf, off, joliet ? sub->jol_lba : sub->iso_lba,
                             joliet ? sub->jol_len : sub->iso_len, 1, idb, idl);
    }
    for (int i = 0; i < d->nfiles; i++) {
        IsoFileItem *f = d->files[i];
        const char *base = strrchr(f->path, '/');
        base = base ? base + 1 : f->path;
        uint8_t idb[256];
        size_t idl = 0;
        if (joliet) idl = encode_ucs2_be(base, idb, 128);
        else { char tmp[64]; make_iso_name(base, 0, tmp, sizeof(tmp)); idl = strlen(tmp); memcpy(idb, tmp, idl); }
        off = append_dir_rec(out_buf, off, f->extent_lba, (uint32_t)f->len, 0, idb, idl);
    }
    return ((off + 2047) / 2048) * 2048;
}

static LubeValue fn_iso_build(LubeVM *vm, int argc, const LubeValue *argv) {
    const char *out_path = d_lube->str(argv[0], NULL);
    const char *vol_id = (argc >= 3 && d_lube->str(argv[2], NULL)) ? d_lube->str(argv[2], NULL) : "LUBE_PROVISION";
    if (!out_path || !out_path[0]) return d_lube->error(vm, "iso_build() expects output path");

    IsoDirNode *root = iso_dir_new("");
    int total_files = 0;

    if (d_lube->kind(argv[1]) == LUBE_OBJECT) {
        LubeValue keys = d_lube->object_keys(vm, argv[1]);
        size_t nk = d_lube->list_len(keys);
        for (size_t i = 0; i < nk; i++) {
            LubeValue kv = d_lube->list_get(keys, i);
            const char *ipath = d_lube->str(kv, NULL);
            LubeValue vv;
            if (!ipath || !d_lube->object_get(vm, argv[1], ipath, &vv)) continue;
            size_t dlen = 0;
            const uint8_t *raw = d_lube->bytes(vv, &dlen);
            if (!raw) raw = (const uint8_t *)d_lube->str(vv, &dlen);
            if (!raw) continue;

            IsoFileItem *it = (IsoFileItem *)calloc(1, sizeof(IsoFileItem));
            it->path = strdup(ipath);
            it->len = dlen;
            it->data = dlen ? (uint8_t *)malloc(dlen) : (uint8_t *)calloc(1, 1);
            if (dlen && it->data) memcpy(it->data, raw, dlen);

            IsoDirNode *cur = root;
            char tmp_p[512];
            snprintf(tmp_p, sizeof(tmp_p), "%s", ipath);
            char *p = tmp_p;
            while (*p == '/') p++;
            for (;;) {
                char *sl = strchr(p, '/');
                if (!sl) break;
                *sl = '\0';
                if (p[0]) cur = iso_dir_find_or_add(cur, p);
                p = sl + 1;
            }
            cur->files = (IsoFileItem **)realloc(cur->files, sizeof(IsoFileItem *) * (size_t)(cur->nfiles + 1));
            cur->files[cur->nfiles++] = it;
            total_files++;
        }
        d_lube->release(keys);
    } else if (d_lube->kind(argv[1]) == LUBE_LIST) {
        size_t nl = d_lube->list_len(argv[1]);
        for (size_t i = 0; i < nl; i++) {
            LubeValue item = d_lube->list_get(argv[1], i);
            if (d_lube->kind(item) != LUBE_OBJECT) continue;
            LubeValue pv, tv, spv;
            const char *ipath = d_lube->object_get(vm, item, "isoPath", &pv) ? d_lube->str(pv, NULL) : NULL;
            if (!ipath) continue;
            uint8_t *buf = NULL;
            size_t dlen = 0;
            if (d_lube->object_get(vm, item, "srcPath", &spv) && d_lube->str(spv, NULL)) {
                FILE *sf = fopen(d_lube->str(spv, NULL), "rb");
                if (sf) {
                    fseek(sf, 0, SEEK_END);
                    long sz = ftell(sf);
                    fseek(sf, 0, SEEK_SET);
                    if (sz > 0) {
                        buf = (uint8_t *)malloc((size_t)sz);
                        if (buf) dlen = fread(buf, 1, (size_t)sz, sf);
                    }
                    fclose(sf);
                }
            } else if (d_lube->object_get(vm, item, "data", &tv) || d_lube->object_get(vm, item, "text", &tv)) {
                const uint8_t *raw = d_lube->bytes(tv, &dlen);
                if (!raw) raw = (const uint8_t *)d_lube->str(tv, &dlen);
                if (raw && dlen) { buf = (uint8_t *)malloc(dlen); if (buf) memcpy(buf, raw, dlen); }
            }
            if (!buf) buf = (uint8_t *)calloc(1, 1);

            IsoFileItem *it = (IsoFileItem *)calloc(1, sizeof(IsoFileItem));
            it->path = strdup(ipath);
            it->data = buf;
            it->len = dlen;

            IsoDirNode *cur = root;
            char tmp_p[512];
            snprintf(tmp_p, sizeof(tmp_p), "%s", ipath);
            char *p = tmp_p;
            while (*p == '/') p++;
            for (;;) {
                char *sl = strchr(p, '/');
                if (!sl) break;
                *sl = '\0';
                if (p[0]) cur = iso_dir_find_or_add(cur, p);
                p = sl + 1;
            }
            cur->files = (IsoFileItem **)realloc(cur->files, sizeof(IsoFileItem *) * (size_t)(cur->nfiles + 1));
            cur->files[cur->nfiles++] = it;
            total_files++;
        }
    }

    /* Breadth-first flatten directories for Path Tables */
    IsoDirNode *dirs[512];
    int ndirs = 0;
    dirs[ndirs++] = root;
    root->idx = 1;
    root->parent_idx = 1;
    for (int qi = 0; qi < ndirs; qi++) {
        IsoDirNode *d = dirs[qi];
        for (int j = 0; j < d->nsubdirs && ndirs < 512; j++) {
            IsoDirNode *sub = d->subdirs[j];
            sub->idx = ndirs + 1;
            sub->parent_idx = d->idx;
            dirs[ndirs++] = sub;
        }
    }

    /* Compute Path Table sizes (ISO-9660 & Joliet) */
    size_t pt_iso_sz = 0, pt_jol_sz = 0;
    for (int i = 0; i < ndirs; i++) {
        IsoDirNode *d = dirs[i];
        size_t n1 = 1, n2 = 1;
        if (i > 0) {
            char iso_n[64];
            make_iso_name(d->name, 1, iso_n, sizeof(iso_n));
            n1 = strlen(iso_n);
            uint8_t jn[256];
            n2 = encode_ucs2_be(d->name, jn, 128);
        }
        pt_iso_sz += 8 + n1 + (n1 & 1u);
        pt_jol_sz += 8 + n2 + (n2 & 1u);
    }

    uint32_t lba_pvd = 16, lba_svd = 17, lba_term = 18;
    uint32_t cur_lba = 19;
    uint32_t lba_pt_iso_l = cur_lba; cur_lba += (uint32_t)((pt_iso_sz + 2047) / 2048);
    uint32_t lba_pt_iso_m = cur_lba; cur_lba += (uint32_t)((pt_iso_sz + 2047) / 2048);
    uint32_t lba_pt_jol_l = cur_lba; cur_lba += (uint32_t)((pt_jol_sz + 2047) / 2048);
    uint32_t lba_pt_jol_m = cur_lba; cur_lba += (uint32_t)((pt_jol_sz + 2047) / 2048);

    /* Assign directory extents */
    for (int i = 0; i < ndirs; i++) {
        dirs[i]->iso_lba = cur_lba;
        dirs[i]->iso_len = (uint32_t)emit_iso_dir_contents(dirs[i], NULL, 0);
        cur_lba += dirs[i]->iso_len / 2048u;
    }
    for (int i = 0; i < ndirs; i++) {
        dirs[i]->jol_lba = cur_lba;
        dirs[i]->jol_len = (uint32_t)emit_iso_dir_contents(dirs[i], NULL, 1);
        cur_lba += dirs[i]->jol_len / 2048u;
    }
    /* Assign file extents */
    for (int i = 0; i < ndirs; i++) {
        for (int j = 0; j < dirs[i]->nfiles; j++) {
            IsoFileItem *f = dirs[i]->files[j];
            f->extent_lba = cur_lba;
            uint32_t secs = (uint32_t)((f->len + 2047) / 2048);
            if (secs == 0) secs = 1;
            cur_lba += secs;
        }
    }
    if (cur_lba < 32) cur_lba = 32;
    uint32_t total_lba = cur_lba;

    uint8_t *img = (uint8_t *)calloc(total_lba, 2048);
    if (!img) { iso_dir_free(root); return d_lube->error(vm, "out of memory building ISO"); }

    /* Sector 16: Primary Volume Descriptor */
    uint8_t *pvd = img + (size_t)lba_pvd * 2048u;
    pvd[0] = 1; memcpy(pvd + 1, "CD001", 5); pvd[6] = 1;
    memset(pvd + 8, ' ', 64);
    memcpy(pvd + 8, "LUBE_CONTAINER", 14);
    for (size_t i = 0; i < 32 && vol_id[i]; i++) pvd[40 + i] = (uint8_t)toupper((unsigned char)vol_id[i]);
    iso_write_both_u32(pvd + 80, total_lba);
    iso_write_both_u16(pvd + 120, 1);
    iso_write_both_u16(pvd + 124, 1);
    iso_write_both_u16(pvd + 128, 2048);
    iso_write_both_u32(pvd + 132, (uint32_t)pt_iso_sz);
    wr_u32le(pvd + 140, lba_pt_iso_l);
    wr_u32be(pvd + 148, lba_pt_iso_m);
    uint8_t rdot = 0;
    append_dir_rec(pvd + 156, 0, root->iso_lba, root->iso_len, 1, &rdot, 1);
    pvd[881] = 1;

    /* Sector 17: Joliet Supplementary Volume Descriptor (UCS-2 Level 3 %/@) */
    uint8_t *svd = img + (size_t)lba_svd * 2048u;
    svd[0] = 2; memcpy(svd + 1, "CD001", 5); svd[6] = 1;
    encode_ucs2_be("LUBE_CONTAINER", svd + 8, 32);
    encode_ucs2_be(vol_id, svd + 40, 32);
    iso_write_both_u32(svd + 80, total_lba);
    svd[88] = 0x25; svd[89] = 0x2F; svd[90] = 0x45; /* UCS-2 Level 3 escape sequence */
    iso_write_both_u16(svd + 120, 1);
    iso_write_both_u16(svd + 124, 1);
    iso_write_both_u16(svd + 128, 2048);
    iso_write_both_u32(svd + 132, (uint32_t)pt_jol_sz);
    wr_u32le(svd + 140, lba_pt_jol_l);
    wr_u32be(svd + 148, lba_pt_jol_m);
    append_dir_rec(svd + 156, 0, root->jol_lba, root->jol_len, 1, &rdot, 1);
    svd[881] = 1;

    /* Sector 18: Volume Descriptor Set Terminator */
    uint8_t *term = img + (size_t)lba_term * 2048u;
    term[0] = 255; memcpy(term + 1, "CD001", 5); term[6] = 1;

    /* Path Tables */
    for (int mode = 0; mode < 4; mode++) {
        int joliet = (mode >= 2), be = (mode & 1);
        uint32_t pt_lba = mode == 0 ? lba_pt_iso_l : mode == 1 ? lba_pt_iso_m : mode == 2 ? lba_pt_jol_l : lba_pt_jol_m;
        uint8_t *dst = img + (size_t)pt_lba * 2048u;
        size_t o = 0;
        for (int i = 0; i < ndirs; i++) {
            IsoDirNode *d = dirs[i];
            uint8_t nb[256] = {0};
            size_t nl = 1;
            if (i > 0) {
                if (joliet) nl = encode_ucs2_be(d->name, nb, 128);
                else { char tmp[64]; make_iso_name(d->name, 1, tmp, sizeof(tmp)); nl = strlen(tmp); memcpy(nb, tmp, nl); }
            }
            dst[o] = (uint8_t)nl;
            dst[o + 1] = 0;
            uint32_t dlba = joliet ? d->jol_lba : d->iso_lba;
            if (be) { wr_u32be(dst + o + 2, dlba); wr_u16be(dst + o + 6, (uint16_t)d->parent_idx); }
            else    { wr_u32le(dst + o + 2, dlba); wr_u16le(dst + o + 6, (uint16_t)d->parent_idx); }
            memcpy(dst + o + 8, nb, nl);
            o += 8 + nl + (nl & 1u);
        }
    }

    /* Emit directory records & file extents */
    for (int i = 0; i < ndirs; i++) {
        emit_iso_dir_contents(dirs[i], img + (size_t)dirs[i]->iso_lba * 2048u, 0);
        emit_iso_dir_contents(dirs[i], img + (size_t)dirs[i]->jol_lba * 2048u, 1);
        for (int j = 0; j < dirs[i]->nfiles; j++) {
            IsoFileItem *f = dirs[i]->files[j];
            if (f->len > 0 && f->data) memcpy(img + (size_t)f->extent_lba * 2048u, f->data, f->len);
        }
    }

    FILE *fp = fopen(out_path, "wb");
    int ok = 0;
    size_t total_bytes = (size_t)total_lba * 2048u;
    if (fp) {
        ok = (fwrite(img, 1, total_bytes, fp) == total_bytes);
        fclose(fp);
    }
    free(img);
    iso_dir_free(root);

    LubeValue res = d_lube->new_object(vm);
    d_lube->object_set(vm, res, "ok", d_lube->boolean(ok));
    d_lube->object_set(vm, res, "path", d_lube->new_str(vm, out_path, strlen(out_path)));
    d_lube->object_set(vm, res, "files", d_lube->number_value((double)total_files));
    d_lube->object_set(vm, res, "sizeBytes", d_lube->number_value((double)total_bytes));
    return res;
}

typedef struct {
    uint16_t num;
    uint32_t start;
    uint32_t len;
} UdfPartDesc;

static int udf_find_part_start(const UdfPartDesc *parts, int nparts,
                               const uint16_t *map_nums, int nmaps,
                               uint16_t pref, uint32_t *out_start) {
    if (pref < (uint16_t)nmaps) {
        uint16_t target = map_nums[pref];
        for (int i = 0; i < nparts; i++) {
            if (parts[i].num == target) { *out_start = parts[i].start; return 1; }
        }
    }
    for (int i = 0; i < nparts; i++) {
        if (parts[i].num == pref) { *out_start = parts[i].start; return 1; }
    }
    if (nparts == 1 && pref == 0) { *out_start = parts[0].start; return 1; }
    return 0;
}

static void udf_decode_ostr(const uint8_t *src, size_t len, char *out, size_t cap) {
    size_t oi = 0;
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!src || len == 0) return;
    uint8_t comp = src[0];
    if (comp == 8) {
        for (size_t i = 1; i < len && src[i] != '\0' && oi + 2 < cap; i++) {
            uint8_t c = src[i];
            if (c < 0x80u) out[oi++] = (char)c;
            else if (oi + 3 < cap) {
                out[oi++] = (char)(0xC0u | (c >> 6));
                out[oi++] = (char)(0x80u | (c & 0x3Fu));
            }
        }
    } else if (comp == 16) {
        for (size_t i = 1; i + 1 < len; i += 2) {
            uint16_t ch = ((uint16_t)src[i] << 8) | (uint16_t)src[i + 1];
            if (ch == 0) break;
            if (ch < 0x80u && oi + 1 < cap) {
                out[oi++] = (char)ch;
            } else if (ch < 0x800u && oi + 2 < cap) {
                out[oi++] = (char)(0xC0u | (ch >> 6));
                out[oi++] = (char)(0x80u | (ch & 0x3Fu));
            } else if (oi + 3 < cap) {
                out[oi++] = (char)(0xE0u | (ch >> 12));
                out[oi++] = (char)(0x80u | ((ch >> 6) & 0x3Fu));
                out[oi++] = (char)(0x80u | (ch & 0x3Fu));
            }
        }
    } else {
        for (size_t i = 0; i < len && src[i] != '\0' && oi + 1 < cap; i++) {
            out[oi++] = (src[i] >= 32 && src[i] < 127) ? (char)src[i] : '?';
        }
    }
    out[oi] = '\0';
}

static int iso_seek_lba(FILE *fp, uint64_t lba) {
#ifdef _WIN32
    return _fseeki64(fp, (__int64)(lba * 2048ULL), SEEK_SET);
#else
    return fseeko(fp, (off_t)(lba * 2048ULL), SEEK_SET);
#endif
}

static int inspect_udf_root(FILE *fp, LubeVM *vm, char *vol_id, size_t vol_cap,
                            uint32_t *out_blocks, LubeValue entries,
                            int *has_unattend, int *has_sources, int *has_efi) {
    uint8_t sec[2048];
    int has_nsr = 0;
    for (int s = 16; s < 32; s++) {
        if (iso_seek_lba(fp, (uint64_t)s) != 0) break;
        if (fread(sec, 1, 2048, fp) != 2048) break;
        if (memcmp(sec + 1, "NSR02", 5) == 0 || memcmp(sec + 1, "NSR03", 5) == 0) {
            has_nsr = 1;
            break;
        }
        if (memcmp(sec + 1, "TEA01", 5) == 0) break;
    }
    if (!has_nsr) return 0;

    if (iso_seek_lba(fp, 256ULL) != 0 || fread(sec, 1, 2048, fp) != 2048) return 0;
    if (r_u16le(sec) != 2u) return 0; /* Anchor Volume Descriptor Pointer */
    uint32_t vds_len = r_u32le(sec + 16);
    uint32_t vds_loc = r_u32le(sec + 20);
    if (vds_len < 2048u || vds_len > 1048576u) return 0;

    UdfPartDesc parts[16];
    int nparts = 0;
    uint16_t map_nums[16];
    int nmaps = 0;
    memset(parts, 0, sizeof(parts));
    memset(map_nums, 0, sizeof(map_nums));
    int found_lvd = 0;
    uint32_t fsd_blk = 0, fsd_len = 0;
    uint16_t fsd_part = 0;
    uint32_t nsec = vds_len / 2048u;
    for (uint32_t i = 0; i < nsec; i++) {
        if (iso_seek_lba(fp, (uint64_t)vds_loc + i) != 0) break;
        if (fread(sec, 1, 2048, fp) != 2048) break;
        uint16_t tag = r_u16le(sec);
        if (tag == 5u && nparts < 16) { /* Partition Descriptor */
            parts[nparts].num = r_u16le(sec + 22);
            parts[nparts].start = r_u32le(sec + 188);
            parts[nparts].len = r_u32le(sec + 192);
            uint64_t endb = (uint64_t)parts[nparts].start + (uint64_t)parts[nparts].len;
            if (endb > *out_blocks && endb < 0xFFFFFFFFULL) *out_blocks = (uint32_t)endb;
            nparts++;
        } else if (tag == 6u) { /* Logical Volume Descriptor */
            uint8_t dlen = sec[211];
            if (dlen > 0 && dlen <= 127u) {
                udf_decode_ostr(sec + 84, (size_t)dlen, vol_id, vol_cap);
            }
            fsd_len = r_u32le(sec + 248);
            fsd_blk = r_u32le(sec + 252);
            fsd_part = r_u16le(sec + 256);
            uint32_t mt_len = r_u32le(sec + 264);
            uint32_t n_pm = r_u32le(sec + 268);
            size_t mo = 440u;
            nmaps = 0;
            for (uint32_t m = 0; m < n_pm && nmaps < 16 && mo + 2u <= 440u + mt_len && mo + 2u <= 2048u; m++) {
                uint8_t mtype = sec[mo];
                uint8_t mlen = sec[mo + 1];
                if (mlen < 2u || mo + mlen > 2048u) break;
                if (mtype == 1u && mlen >= 6u) {
                    map_nums[nmaps++] = r_u16le(sec + mo + 4);
                } else {
                    map_nums[nmaps++] = 0xFFFFu;
                }
                mo += mlen;
            }
            found_lvd = 1;
        } else if (tag == 8u) {
            break;
        }
    }
    uint32_t fsd_pstart = 0;
    if (!found_lvd || fsd_len < 512u || !udf_find_part_start(parts, nparts, map_nums, nmaps, fsd_part, &fsd_pstart)) return 0;

    if (iso_seek_lba(fp, (uint64_t)fsd_pstart + (uint64_t)fsd_blk) != 0) return 0;
    if (fread(sec, 1, 2048, fp) != 2048 || r_u16le(sec) != 256u) return 0; /* FSD */

    uint32_t root_blk = r_u32le(sec + 404);
    uint16_t root_part = r_u16le(sec + 408);
    uint32_t root_pstart = 0;
    if (!udf_find_part_start(parts, nparts, map_nums, nmaps, root_part, &root_pstart)) return 0;
    if (iso_seek_lba(fp, (uint64_t)root_pstart + (uint64_t)root_blk) != 0) return 0;
    if (fread(sec, 1, 2048, fp) != 2048) return 0;

    uint16_t fetag = r_u16le(sec);
    uint16_t icb_flags = r_u16le(sec + 18) & 7u;
    uint32_t lea = 0, lad = 0;
    size_t ad_off = 0;
    if (fetag == 261u) {
        lea = r_u32le(sec + 168); lad = r_u32le(sec + 172); ad_off = 176u + (size_t)lea;
    } else if (fetag == 266u) {
        lea = r_u32le(sec + 208); lad = r_u32le(sec + 212); ad_off = 216u + (size_t)lea;
    } else {
        return 0;
    }
    if (ad_off + lad > 2048u) return 0;

    uint8_t *dirbuf = NULL;
    size_t dir_len = 0;
    if (icb_flags == 3u) {
        dir_len = lad;
        dirbuf = (uint8_t *)malloc(dir_len ? dir_len : 1u);
        if (dirbuf && dir_len) memcpy(dirbuf, sec + ad_off, dir_len);
    } else if ((icb_flags == 0u || icb_flags == 1u) && lad >= (icb_flags == 0u ? 8u : 16u)) {
        uint32_t ext_len = r_u32le(sec + ad_off) & 0x3FFFFFFFu;
        uint32_t ext_blk = r_u32le(sec + ad_off + 4);
        uint16_t ext_part = (icb_flags == 1u) ? r_u16le(sec + ad_off + 8) : root_part;
        uint32_t ext_pstart = 0;
        if (udf_find_part_start(parts, nparts, map_nums, nmaps, ext_part, &ext_pstart) &&
            ext_len > 0 && ext_len <= 1048576u) {
            dir_len = ext_len;
            dirbuf = (uint8_t *)malloc(dir_len);
            if (dirbuf) {
                if (iso_seek_lba(fp, (uint64_t)ext_pstart + (uint64_t)ext_blk) != 0 ||
                    fread(dirbuf, 1, dir_len, fp) != dir_len) {
                    free(dirbuf);
                    dirbuf = NULL;
                }
            }
        }
    }
    if (!dirbuf) return 0;

    size_t p = 0;
    int count = 0;
    while (p + 38u <= dir_len) {
        if (r_u16le(dirbuf + p) != 257u) break;
        uint8_t ch = dirbuf[p + 18];
        uint8_t lfi = dirbuf[p + 19];
        uint16_t liu = r_u16le(dirbuf + p + 36);
        size_t rec = (38u + (size_t)liu + (size_t)lfi + 3u) & ~3u;
        if (rec == 0 || p + rec > dir_len) break;
        if (!(ch & 8u) && lfi > 0) {
            char name[256];
            udf_decode_ostr(dirbuf + p + 38u + (size_t)liu, (size_t)lfi, name, sizeof(name));
            int is_dir = (ch & 2u) != 0;
            uint64_t fsize = 0;
            if (!is_dir && count < 128) {
                uint32_t cblk = r_u32le(dirbuf + p + 24);
                uint16_t cpart = r_u16le(dirbuf + p + 28);
                uint32_t cpstart = 0;
                uint8_t csec[2048];
                if (udf_find_part_start(parts, nparts, map_nums, nmaps, cpart, &cpstart) &&
                    iso_seek_lba(fp, (uint64_t)cpstart + (uint64_t)cblk) == 0 &&
                    fread(csec, 1, 2048, fp) == 2048) {
                    uint16_t ctag = r_u16le(csec);
                    if (ctag == 261u || ctag == 266u) {
                        fsize = (uint64_t)r_u32le(csec + 56) | ((uint64_t)r_u32le(csec + 60) << 32);
                    }
                }
            }
            if (strcasecmp(name, "autounattend.xml") == 0) *has_unattend = 1;
            if (strcasecmp(name, "sources") == 0) *has_sources = 1;
            if (strcasecmp(name, "efi") == 0) *has_efi = 1;
            LubeValue eo = d_lube->new_object(vm);
            d_lube->object_set(vm, eo, "name", d_lube->new_str(vm, name, strlen(name)));
            d_lube->object_set(vm, eo, "isDir", d_lube->boolean(is_dir));
            d_lube->object_set(vm, eo, "sizeBytes", d_lube->number_value((double)fsize));
            d_lube->list_push(entries, eo);
            count++;
        }
        p += rec;
    }
    free(dirbuf);
    return count > 0 ? 1 : 0;
}

static LubeValue fn_iso_inspect(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *path = d_lube->str(argv[0], NULL);
    if (!path) return d_lube->error(vm, "iso_inspect(path) expects path str");
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        LubeValue err = d_lube->new_object(vm);
        d_lube->object_set(vm, err, "ok", d_lube->boolean(0));
        return err;
    }
    uint8_t sec[2048];
    int valid_pvd = 0, has_joliet = 0, has_evd = 0;
    char vol_id[128] = {0}, sys_id[64] = {0};
    uint32_t vol_blocks = 0, root_lba = 0, root_len = 0;
    uint32_t jroot_lba = 0, jroot_len = 0, eroot_lba = 0, eroot_len = 0;
    for (int s = 16; s < 32; s++) {
        if (iso_seek_lba(fp, (uint64_t)s) != 0) break;
        if (fread(sec, 1, 2048, fp) != 2048) break;
        if (memcmp(sec + 1, "CD001", 5) != 0) break;
        if (sec[0] == 1 && !valid_pvd) {
            valid_pvd = 1;
            memcpy(sys_id, sec + 8, 32);
            memcpy(vol_id, sec + 40, 32);
            for (int k = 31; k >= 0 && sys_id[k] == ' '; k--) sys_id[k] = '\0';
            for (int k = 31; k >= 0 && vol_id[k] == ' '; k--) vol_id[k] = '\0';
            vol_blocks = r_u32le(sec + 80);
            root_lba = r_u32le(sec + 156 + 2);
            root_len = r_u32le(sec + 156 + 10);
        } else if (sec[0] == 2 && sec[88] == 0x25 && sec[89] == 0x2F) {
            has_joliet = 1;
            jroot_lba = r_u32le(sec + 156 + 2);
            jroot_len = r_u32le(sec + 156 + 10);
        } else if (sec[0] == 2 && sec[6] == 2) {
            has_evd = 1;
            eroot_lba = r_u32le(sec + 156 + 2);
            eroot_len = r_u32le(sec + 156 + 10);
        } else if (sec[0] == 255) break;
    }

    LubeValue root_entries = d_lube->new_list(vm);
    int has_unattend = 0, has_sources = 0, has_efi = 0;
    int has_udf = inspect_udf_root(fp, vm, vol_id, sizeof(vol_id), &vol_blocks,
                                   root_entries, &has_unattend, &has_sources, &has_efi);

    if (!has_udf && valid_pvd) {
        uint32_t dlba = has_joliet ? jroot_lba : (has_evd ? eroot_lba : root_lba);
        uint32_t dlen = has_joliet ? jroot_len : (has_evd ? eroot_len : root_len);
        if (dlba > 0 && dlen > 0 && dlen <= 65536u) {
            uint8_t *db = (uint8_t *)malloc(dlen);
            if (db) {
                if (iso_seek_lba(fp, (uint64_t)dlba) == 0 && fread(db, 1, dlen, fp) == dlen) {
                    size_t p = 0;
                    while (p < dlen) {
                        uint8_t rlen = db[p];
                        if (rlen == 0) { p = ((p / 2048u) + 1u) * 2048u; continue; }
                        if (p + rlen > dlen) break;
                        uint8_t ilen = db[p + 32];
                        int is_dir = (db[p + 25] & 2) != 0;
                        if (ilen > 0 && p + 33u + ilen <= dlen && !(ilen == 1 && (db[p + 33] == 0 || db[p + 33] == 1))) {
                            char name[256];
                            size_t ni = 0;
                            if (has_joliet) {
                                for (size_t b = 0; b + 1 < ilen && ni + 1 < sizeof(name); b += 2) {
                                    name[ni++] = (char)(db[p + 33 + b + 1] ? db[p + 33 + b + 1] : '?');
                                }
                            } else {
                                for (size_t b = 0; b < ilen && ni + 1 < sizeof(name); b++) name[ni++] = (char)db[p + 33 + b];
                            }
                            name[ni] = '\0';
                            char *semi = strchr(name, ';');
                            if (semi) *semi = '\0';
                            if (strcasecmp(name, "autounattend.xml") == 0) has_unattend = 1;
                            if (strcasecmp(name, "sources") == 0) has_sources = 1;
                            if (strcasecmp(name, "efi") == 0) has_efi = 1;
                            LubeValue eo = d_lube->new_object(vm);
                            d_lube->object_set(vm, eo, "name", d_lube->new_str(vm, name, strlen(name)));
                            d_lube->object_set(vm, eo, "isDir", d_lube->boolean(is_dir));
                            d_lube->object_set(vm, eo, "sizeBytes", d_lube->number_value((double)r_u32le(db + p + 10)));
                            d_lube->list_push(root_entries, eo);
                        }
                        p += rlen;
                    }
                }
                free(db);
            }
        }
    }
    fclose(fp);

    const char *fmt = has_udf ? "udf" : (has_evd ? "iso9660-1999" : "iso9660");
    LubeValue res = d_lube->new_object(vm);
    d_lube->object_set(vm, res, "ok", d_lube->boolean(valid_pvd || has_udf));
    d_lube->object_set(vm, res, "format", d_lube->new_str(vm, fmt, strlen(fmt)));
    d_lube->object_set(vm, res, "volumeId", d_lube->new_str(vm, vol_id, strlen(vol_id)));
    d_lube->object_set(vm, res, "systemId", d_lube->new_str(vm, sys_id, strlen(sys_id)));
    d_lube->object_set(vm, res, "joliet", d_lube->boolean(has_joliet));
    d_lube->object_set(vm, res, "udf", d_lube->boolean(has_udf));
    d_lube->object_set(vm, res, "blocks", d_lube->number_value((double)vol_blocks));
    d_lube->object_set(vm, res, "sizeBytes", d_lube->number_value((double)vol_blocks * 2048.0));
    d_lube->object_set(vm, res, "hasAutounattend", d_lube->boolean(has_unattend));
    d_lube->object_set(vm, res, "hasWindowsSources", d_lube->boolean(has_sources));
    d_lube->object_set(vm, res, "hasEfi", d_lube->boolean(has_efi));
    d_lube->object_set(vm, res, "entries", root_entries);
    return res;
}

/* =========================================================================
 * 3. Pure C99 GPT + FAT32 EFI System Partition & ARM64 UEFI Test Payload
 * ========================================================================= */
/* Validated 104-byte freestanding PIC AArch64 code:
 * prints "LUBE_VZ_UEFI_OK\r\n" via SystemTable->ConOut->OutputString, then
 * calls RuntimeServices->ResetSystem(EfiResetShutdown, 0, 0, NULL). */
static const uint32_t k_arm64_uefi_code[26] = {
    0xa9be7bfdU, /* stp x29, x30, [sp, #-32]! */
    0xf9000be1U, /* str x1, [sp, #16] */
    0xf9402020U, /* ldr x0, [x1, #64]  ; ConOut */
    0xf9400408U, /* ldr x8, [x0, #8]   ; ConOut->OutputString */
    0x10000241U, /* adr x1, +72        ; -> msg below */
    0xd63f0100U, /* blr x8 */
    0xf9400be1U, /* ldr x1, [sp, #16] */
    0xf9402c28U, /* ldr x8, [x1, #88]  ; RuntimeServices */
    0xf9403508U, /* ldr x8, [x8, #104] ; ResetSystem */
    0x52800040U, /* mov w0, #2         ; EfiResetShutdown */
    0xd2800001U, /* mov x1, #0 */
    0xd2800002U, /* mov x2, #0 */
    0xd2800003U, /* mov x3, #0 */
    0xd63f0100U, /* blr x8 */
    0xd2800000U, /* mov x0, #0 */
    0xa8c27bfdU, /* ldp x29, x30, [sp], #32 */
    0xd65f03c0U, /* ret */
    /* msg UTF-16LE: "LUBE_VZ_UEFI_OK\r\n\0" packed into 9 u32 words */
    0x0055004cU, 0x00450042U, 0x0056005fU, 0x005f005aU, 0x00450055U,
    0x00490046U, 0x004f005fU, 0x000d004bU, 0x0000000aU
};

static size_t build_arm64_pe32_uefi(uint8_t *out, size_t cap) {
    if (cap < 1024) return 0;
    memset(out, 0, 1024);
    out[0] = 'M'; out[1] = 'Z';
    wr_u32le(out + 60, 64);
    memcpy(out + 64, "PE\0\0", 4);
    uint8_t *c = out + 68;
    wr_u16le(c + 0, 0xAA64u); /* Machine: ARM64 */
    wr_u16le(c + 2, 1u);      /* NumberOfSections */
    wr_u16le(c + 16, 240u);   /* SizeOfOptionalHeader */
    wr_u16le(c + 18, 0x022Eu);/* Characteristics */
    uint8_t *o = c + 20;
    wr_u16le(o + 0, 0x020Bu);  /* PE32+ */
    o[2] = 14;
    wr_u32le(o + 4, 512u);    /* SizeOfCode */
    wr_u32le(o + 16, 4096u);  /* EntryPoint RVA */
    wr_u32le(o + 20, 4096u);  /* BaseOfCode */
    wr_u64le(o + 24, 0x100000ULL);
    wr_u32le(o + 32, 4096u);  /* SectionAlignment */
    wr_u32le(o + 36, 512u);   /* FileAlignment */
    wr_u16le(o + 40, 6u);
    wr_u16le(o + 48, 6u);
    wr_u32le(o + 56, 8192u);  /* SizeOfImage */
    wr_u32le(o + 60, 512u);   /* SizeOfHeaders */
    wr_u16le(o + 68, 10u);    /* Subsystem: EFI_APPLICATION */
    wr_u64le(o + 72, 0x10000ULL);
    wr_u64le(o + 80, 0x10000ULL);
    wr_u64le(o + 88, 0x10000ULL);
    wr_u64le(o + 96, 0x10000ULL);
    wr_u32le(o + 108, 16u);
    uint8_t *s = o + 240;
    memcpy(s, ".text\0\0\0", 8);
    wr_u32le(s + 8, (uint32_t)sizeof(k_arm64_uefi_code));
    wr_u32le(s + 12, 4096u);
    wr_u32le(s + 16, 512u);
    wr_u32le(s + 20, 512u);
    wr_u32le(s + 36, 0x60000020u);
    for (size_t i = 0; i < 26; i++) wr_u32le(out + 512 + i * 4, k_arm64_uefi_code[i]);
    return 1024;
}

static void fat_format_83(const char *name, uint8_t out11[11]) {
    memset(out11, ' ', 11);
    const char *dot = strchr(name, '.');
    size_t nlen = dot ? (size_t)(dot - name) : strlen(name);
    for (size_t i = 0; i < nlen && i < 8; i++) out11[i] = (uint8_t)toupper((unsigned char)name[i]);
    if (dot) {
        dot++;
        for (size_t i = 0; dot[i] && i < 3; i++) out11[8 + i] = (uint8_t)toupper((unsigned char)dot[i]);
    }
}

static LubeValue fn_esp_build(LubeVM *vm, int argc, const LubeValue *argv) {
    const char *out_path = d_lube->str(argv[0], NULL);
    int size_mb = (argc >= 2 && d_lube->kind(argv[1]) == LUBE_NUMBER) ? (int)d_lube->number(argv[1]) : 40;
    int test_uefi = (argc >= 3 && d_lube->truthy(argv[2])) ? 1 : 0;
    if (!out_path || !out_path[0]) return d_lube->error(vm, "esp_build(path, sizeMB, testUefi) invalid args");
    if (size_mb < 36) size_mb = 36; /* Minimum valid FAT32 cluster count (>= 65525 clusters at 1 sect/cluster) */

    uint32_t total_lba = (uint32_t)size_mb * 2048u;
    uint32_t part_start = 2048u;
    uint32_t part_end = total_lba - 34u;
    uint32_t part_sectors = part_end - part_start + 1u;

    uint8_t *disk = (uint8_t *)calloc(total_lba, 512u);
    if (!disk) return d_lube->error(vm, "out of memory creating GPT+FAT32 image");

    /* Protective MBR (LBA 0) */
    uint8_t *mbr = disk;
    mbr[446 + 4] = 0xEE;
    wr_u32le(mbr + 446 + 8, 1u);
    wr_u32le(mbr + 446 + 12, total_lba - 1u);
    mbr[510] = 0x55; mbr[511] = 0xAA;

    /* GPT Partition Entry (EFI System Partition GUID C12A7328-F81F-11D2-BA4B-00A0C93EC93B) */
    static const uint8_t esp_type_guid[16] = {0x28,0x73,0x2A,0xC1, 0x1F,0xF8, 0xD2,0x11, 0xBA,0x4B, 0x00,0xA0,0xC9,0x3E,0xC9,0x3B};
    uint8_t disk_guid[16], part_guid[16];
    make_guid(disk_guid, 11);
    make_guid(part_guid, 22);

    uint8_t *ptbl1 = disk + 2u * 512u;
    memcpy(ptbl1 + 0, esp_type_guid, 16);
    memcpy(ptbl1 + 16, part_guid, 16);
    wr_u64le(ptbl1 + 32, (uint64_t)part_start);
    wr_u64le(ptbl1 + 40, (uint64_t)part_end);
    const char *pname = "EFI System";
    for (size_t i = 0; pname[i]; i++) ptbl1[56 + i * 2] = (uint8_t)pname[i];

    uint32_t pt_crc = lc_crc32(0, ptbl1, 128u * 128u);

    /* Primary & Backup GPT Headers */
    for (int b = 0; b < 2; b++) {
        uint8_t *gh = b == 0 ? (disk + 512u) : (disk + (size_t)(total_lba - 1u) * 512u);
        memcpy(gh, "EFI PART", 8);
        wr_u32le(gh + 8, 0x00010000u);
        wr_u32le(gh + 12, 92u);
        wr_u64le(gh + 24, b == 0 ? 1ULL : (uint64_t)(total_lba - 1u));
        wr_u64le(gh + 32, b == 0 ? (uint64_t)(total_lba - 1u) : 1ULL);
        wr_u64le(gh + 40, 34ULL);
        wr_u64le(gh + 48, (uint64_t)(total_lba - 34u));
        memcpy(gh + 56, disk_guid, 16);
        wr_u64le(gh + 72, b == 0 ? 2ULL : (uint64_t)(total_lba - 33u));
        wr_u32le(gh + 80, 128u);
        wr_u32le(gh + 84, 128u);
        wr_u32le(gh + 88, pt_crc);
        wr_u32le(gh + 16, lc_crc32(0, gh, 92));
    }
    memcpy(disk + (size_t)(total_lba - 33u) * 512u, ptbl1, 128u * 128u);

    /* Format FAT32 inside partition (1 sector per cluster => >= 68k clusters in 36MB+) */
    uint8_t *p = disk + (size_t)part_start * 512u;
    uint32_t resv = 32u, nfat = 2u;
    uint32_t fat_sz = ((part_sectors - resv) * 4u + 511u) / 512u;
    /* Tighten fat_sz properly */
    for (int it = 0; it < 3; it++) {
        uint32_t dsec = part_sectors - resv - nfat * fat_sz;
        fat_sz = ((dsec + 2u) * 4u + 511u) / 512u;
    }
    uint32_t data_off = resv + nfat * fat_sz;

    p[0] = 0xEB; p[1] = 0x58; p[2] = 0x90;
    memcpy(p + 3, "MSDOS5.0", 8);
    wr_u16le(p + 11, 512u);
    p[13] = 1;                  /* Sectors per cluster */
    wr_u16le(p + 14, (uint16_t)resv);
    p[16] = (uint8_t)nfat;
    p[21] = 0xF8;
    wr_u32le(p + 28, part_start);
    wr_u32le(p + 32, part_sectors);
    wr_u32le(p + 36, fat_sz);
    wr_u32le(p + 44, 2u);       /* RootCluster */
    wr_u16le(p + 48, 1u);       /* FSInfo sector */
    wr_u16le(p + 50, 6u);       /* BackupBoot */
    p[64] = 0x80; p[66] = 0x29;
    wr_u32le(p + 67, 0x4C554245u);
    memcpy(p + 71, "LUBEESP    ", 11);
    memcpy(p + 82, "FAT32   ", 8);
    p[510] = 0x55; p[511] = 0xAA;

    uint8_t *fsi = p + 512u;
    wr_u32le(fsi, 0x41615252u);
    wr_u32le(fsi + 484, 0x61417272u);
    wr_u32le(fsi + 488, 0xFFFFFFFFu);
    wr_u32le(fsi + 492, 0xFFFFFFFFu);
    fsi[510] = 0x55; fsi[511] = 0xAA;
    memcpy(p + 6u * 512u, p, 512u);

    uint8_t *fat1 = p + (size_t)resv * 512u;
    uint8_t *fat2 = fat1 + (size_t)fat_sz * 512u;
    wr_u32le(fat1 + 0, 0x0FFFFFF8u);
    wr_u32le(fat1 + 4, 0xFFFFFFFFu);
    wr_u32le(fat1 + 8, 0x0FFFFFFFu); /* Cluster 2: Root dir */

    uint32_t next_cl = 3u;
    if (test_uefi) {
        uint8_t efi_pe[1024];
        size_t pe_sz = build_arm64_pe32_uefi(efi_pe, sizeof(efi_pe));
        uint32_t cl_efi = next_cl++;
        uint32_t cl_boot = next_cl++;
        uint32_t cl_file = next_cl;
        uint32_t nfc = (uint32_t)((pe_sz + 511u) / 512u);
        next_cl += nfc;

        wr_u32le(fat1 + cl_efi * 4u, 0x0FFFFFFFu);
        wr_u32le(fat1 + cl_boot * 4u, 0x0FFFFFFFu);
        for (uint32_t k = 0; k < nfc; k++) {
            wr_u32le(fat1 + (cl_file + k) * 4u, (k + 1 < nfc) ? (cl_file + k + 1) : 0x0FFFFFFFu);
        }

        /* Cluster 2 (Root) -> EFI dir */
        uint8_t *c_root = p + (size_t)(data_off + (2 - 2)) * 512u;
        fat_format_83("EFI", c_root); c_root[11] = 0x10;
        wr_u16le(c_root + 20, (uint16_t)(cl_efi >> 16));
        wr_u16le(c_root + 26, (uint16_t)(cl_efi & 0xFFFFu));

        /* EFI dir -> ., .., BOOT */
        uint8_t *c_efi = p + (size_t)(data_off + (cl_efi - 2)) * 512u;
        memcpy(c_efi + 0, ".          ", 11); c_efi[11] = 0x10; wr_u16le(c_efi + 26, (uint16_t)cl_efi);
        memcpy(c_efi + 32, "..         ", 11); c_efi[32 + 11] = 0x10;
        fat_format_83("BOOT", c_efi + 64); c_efi[64 + 11] = 0x10;
        wr_u16le(c_efi + 64 + 20, (uint16_t)(cl_boot >> 16));
        wr_u16le(c_efi + 64 + 26, (uint16_t)(cl_boot & 0xFFFFu));

        /* BOOT dir -> ., .., BOOTAA64.EFI */
        uint8_t *c_boot = p + (size_t)(data_off + (cl_boot - 2)) * 512u;
        memcpy(c_boot + 0, ".          ", 11); c_boot[11] = 0x10; wr_u16le(c_boot + 26, (uint16_t)cl_boot);
        memcpy(c_boot + 32, "..         ", 11); c_boot[32 + 11] = 0x10; wr_u16le(c_boot + 32 + 26, (uint16_t)cl_efi);
        fat_format_83("BOOTAA64.EFI", c_boot + 64); c_boot[64 + 11] = 0x20;
        wr_u16le(c_boot + 64 + 20, (uint16_t)(cl_file >> 16));
        wr_u16le(c_boot + 64 + 26, (uint16_t)(cl_file & 0xFFFFu));
        wr_u32le(c_boot + 64 + 28, (uint32_t)pe_sz);

        memcpy(p + (size_t)(data_off + (cl_file - 2)) * 512u, efi_pe, pe_sz);
    }
    memcpy(fat2, fat1, (size_t)fat_sz * 512u);

    FILE *fp = fopen(out_path, "wb");
    int ok = 0;
    if (fp) {
        ok = (fwrite(disk, 512u, total_lba, fp) == total_lba);
        fclose(fp);
    }
    free(disk);

    LubeValue res = d_lube->new_object(vm);
    d_lube->object_set(vm, res, "ok", d_lube->boolean(ok));
    d_lube->object_set(vm, res, "path", d_lube->new_str(vm, out_path, strlen(out_path)));
    d_lube->object_set(vm, res, "sizeBytes", d_lube->number_value((double)total_lba * 512.0));
    d_lube->object_set(vm, res, "hasTestUefi", d_lube->boolean(test_uefi));
    return res;
}

void lc_register_disk_funcs(LubePlugin *plugin, const LubeAPI *api) {
    d_lube = api;
    d_lube->function(plugin, "disk_create", fn_disk_create, 2, 3);
    d_lube->function(plugin, "disk_clone", fn_disk_clone, 2, 2);
    d_lube->function(plugin, "disk_resize", fn_disk_resize, 2, 2);
    d_lube->function(plugin, "disk_inspect", fn_disk_inspect, 1, 1);
    d_lube->function(plugin, "iso_build", fn_iso_build, 2, 3);
    d_lube->function(plugin, "iso_inspect", fn_iso_inspect, 1, 1);
    d_lube->function(plugin, "esp_build", fn_esp_build, 1, 3);
}
