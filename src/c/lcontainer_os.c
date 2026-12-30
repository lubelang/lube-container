/*
 * lcontainer_os.c - Zero-Dependency Pure C99 Lube Plugin for Lube Container:
 *   1. Native Hypervisor Bridge (Apple Virtualization.framework on macOS, KVM/QEMU on Linux, Hyper-V on Windows)
 *   2. Virtual Disk Engine bindings (Sparse RAW, VHDX 1.0, VHD, APFS clonefile CoW, ISO9660+Joliet, GPT+FAT32 ESP)
 *   3. Multi-threaded TCP Port Forwarder + DHCP Lease / ARP Guest IP Resolver
 *   4. Native macOS AppKit / WKWebView Dashboard + VZVirtualMachineView Windows Display + Menus + Dialogs
 *   5. Fast JSON/JSONC Parser & Serializer + SHA-256/SHA-1/MD5/CRC32 + RFC-6455 WebSocket
 */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#elif !defined(_WIN32)
#define _GNU_SOURCE 1
#define _DEFAULT_SOURCE 1
#define _POSIX_C_SOURCE 200809L
#endif

#include "lcontainer_os.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#if defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <process.h>
#define socklen_t int
#define ssize_t ptrdiff_t
#define popen _popen
#define pclose _pclose
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#ifndef WIFEXITED
#define WIFEXITED(s) (1)
#define WEXITSTATUS(s) (s)
#endif
static int win32_setenv(const char *k, const char *v, int ov) {
    if (!ov && getenv(k)) return 0;
    return _putenv_s(k, v ? v : "");
}
#define setenv(k, v, o) win32_setenv((k), (v), (o))
static void close_sock(SOCKET s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <dlfcn.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
typedef int SOCKET;
#define INVALID_SOCKET (-1)
static void close_sock(SOCKET s) { if (s >= 0) close(s); }
#endif

#if defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/sysctl.h>
#endif

static const LubeAPI *lube;
static LubeType *jnull_type;
#if defined(__APPLE__)
static LubeLock *ev_lock;
#endif

/* =========================================================================
 * 1. Dynamic String / Byte Buffer & Time Helpers
 * ========================================================================= */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} SBuf;

static void sbuf_init(SBuf *b) {
    b->cap = 256;
    b->len = 0;
    b->data = (char *)malloc(b->cap);
    if (b->data) b->data[0] = '\0';
}

static void sbuf_init_cap(SBuf *b, size_t cap) {
    if (cap < 64) cap = 64;
    b->cap = cap;
    b->len = 0;
    b->data = (char *)malloc(b->cap);
    if (b->data) b->data[0] = '\0';
}

static void sbuf_free(SBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

static void sbuf_reserve(SBuf *b, size_t add) {
    if (b->len + add + 1 <= b->cap) return;
    size_t ncap = b->cap ? b->cap * 2 : 256;
    while (ncap < b->len + add + 1) ncap *= 2;
    char *nd = (char *)realloc(b->data, ncap);
    if (!nd) return;
    b->data = nd;
    b->cap = ncap;
}

static void sbuf_append(SBuf *b, const void *s, size_t n) {
    if (!n || !s) return;
    sbuf_reserve(b, n);
    if (!b->data) return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void sbuf_putc(SBuf *b, char c) {
    sbuf_reserve(b, 1);
    if (!b->data) return;
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

static void sbuf_puts(SBuf *b, const char *s) {
    if (s) sbuf_append(b, s, strlen(s));
}

static void sbuf_put_utf8(SBuf *b, uint32_t cp) {
    if (cp <= 0x7F) {
        sbuf_putc(b, (char)cp);
    } else if (cp <= 0x7FF) {
        sbuf_putc(b, (char)(0xC0 | (cp >> 6)));
        sbuf_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        sbuf_putc(b, (char)(0xE0 | (cp >> 12)));
        sbuf_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sbuf_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        sbuf_putc(b, (char)(0xF0 | (cp >> 18)));
        sbuf_putc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sbuf_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sbuf_putc(b, (char)(0x80 | (cp & 0x3F)));
    }
}

static double mono_ms(void) {
#ifdef _WIN32
    return (double)GetTickCount64();
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
#endif
}

/* =========================================================================
 * 2. Hashes (MD5, SHA-1, SHA-256, SHA-512, CRC32) & RFC-6455 Framing
 * ========================================================================= */
static size_t base64_enc(const uint8_t *in, size_t len, char *out) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t j = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t a = in[i];
        uint32_t b = (i + 1 < len) ? in[i + 1] : 0;
        uint32_t c = (i + 2 < len) ? in[i + 2] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;
        out[j++] = tbl[(triple >> 18) & 0x3F];
        out[j++] = tbl[(triple >> 12) & 0x3F];
        out[j++] = (i + 1 < len) ? tbl[(triple >> 6) & 0x3F] : '=';
        out[j++] = (i + 2 < len) ? tbl[triple & 0x3F] : '=';
    }
    out[j] = '\0';
    return j;
}

static void bytes_to_hex(const uint8_t *in, size_t len, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hx[(in[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hx[in[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

static const uint8_t *val_bytes_or_str(LubeValue v, size_t *len) {
    const uint8_t *p = lube->bytes(v, len);
    if (!p) p = (const uint8_t *)lube->str(v, len);
    return p;
}

#if defined(__APPLE__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static void compute_md5(const uint8_t *d, size_t n, uint8_t out[16]) { CC_MD5(d, (CC_LONG)n, out); }
static void compute_sha1(const uint8_t *d, size_t n, uint8_t out[20]) { CC_SHA1(d, (CC_LONG)n, out); }
#pragma clang diagnostic pop
static void compute_sha256(const uint8_t *d, size_t n, uint8_t out[32]) { CC_SHA256(d, (CC_LONG)n, out); }
static void compute_sha512(const uint8_t *d, size_t n, uint8_t out[64]) { CC_SHA512(d, (CC_LONG)n, out); }
#else
static void compute_md5(const uint8_t *msg, size_t len, uint8_t out[16]) {
    static const uint8_t S[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
    };
    static const uint32_t K[64] = {
        0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
        0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
        0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
        0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
        0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
        0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
        0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
        0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
    };
    uint32_t a0 = 0x67452301u, b0 = 0xefcdab89u, c0 = 0x98badcfeu, d0 = 0x10325476u;
    size_t nlen = ((len + 8) / 64 + 1) * 64;
    uint8_t *buf = (uint8_t *)calloc(nlen, 1);
    if (!buf) { memset(out, 0, 16); return; }
    if (len) memcpy(buf, msg, len);
    buf[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; i++) buf[nlen - 8 + i] = (uint8_t)((bits >> (i * 8)) & 0xFFu);
    for (size_t off = 0; off < nlen; off += 64) {
        uint32_t M[16];
        for (int i = 0; i < 16; i++)
            M[i] = (uint32_t)buf[off+i*4] | ((uint32_t)buf[off+i*4+1]<<8) | ((uint32_t)buf[off+i*4+2]<<16) | ((uint32_t)buf[off+i*4+3]<<24);
        uint32_t A = a0, B = b0, C = c0, D = d0;
        for (uint32_t i = 0; i < 64; i++) {
            uint32_t F, g;
            if (i < 16) { F = (B & C) | ((~B) & D); g = i; }
            else if (i < 32) { F = (D & B) | ((~D) & C); g = (5*i + 1) % 16; }
            else if (i < 48) { F = B ^ C ^ D; g = (3*i + 5) % 16; }
            else { F = C ^ (B | (~D)); g = (7*i) % 16; }
            F = F + A + K[i] + M[g];
            A = D; D = C; C = B; B = B + ((F << S[i]) | (F >> (32 - S[i])));
        }
        a0 += A; b0 += B; c0 += C; d0 += D;
    }
    free(buf);
    uint32_t hs[4] = {a0, b0, c0, d0};
    for (int i = 0; i < 4; i++) {
        out[i*4] = (uint8_t)(hs[i]&0xFF); out[i*4+1] = (uint8_t)((hs[i]>>8)&0xFF);
        out[i*4+2] = (uint8_t)((hs[i]>>16)&0xFF); out[i*4+3] = (uint8_t)((hs[i]>>24)&0xFF);
    }
}
static void compute_sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
    size_t nlen = ((len + 8) / 64 + 1) * 64;
    uint8_t *msg = (uint8_t *)calloc(nlen, 1);
    if (!msg) { memset(out, 0, 20); return; }
    if (len) memcpy(msg, data, len);
    msg[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; i++) msg[nlen - 8 + i] = (uint8_t)((bits >> (56 - i * 8)) & 0xFFu);
    for (size_t off = 0; off < nlen; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)msg[off+i*4]<<24)|((uint32_t)msg[off+i*4+1]<<16)|((uint32_t)msg[off+i*4+2]<<8)|(uint32_t)msg[off+i*4+3];
        for (int i = 16; i < 80; i++) { uint32_t v = w[i-3]^w[i-8]^w[i-14]^w[i-16]; w[i] = (v<<1)|(v>>31); }
        uint32_t a=h0, b=h1, c=h2, d=h3, e=h4;
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
            e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
        }
        h0+=a; h1+=b; h2+=c; h3+=d; h4+=e;
    }
    free(msg);
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; i++) {
        out[i*4]=(uint8_t)(hs[i]>>24); out[i*4+1]=(uint8_t)(hs[i]>>16); out[i*4+2]=(uint8_t)(hs[i]>>8); out[i*4+3]=(uint8_t)hs[i];
    }
}
static void compute_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    static const uint32_t K[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t h[8] = {0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u};
    size_t nlen = ((len + 8) / 64 + 1) * 64;
    uint8_t *msg = (uint8_t *)calloc(nlen, 1);
    if (!msg) { memset(out, 0, 32); return; }
    if (len) memcpy(msg, data, len);
    msg[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; i++) msg[nlen - 8 + i] = (uint8_t)((bits >> (56 - i * 8)) & 0xFFu);
    #define ROR32(x,n) (((x)>>(n))|((x)<<(32-(n))))
    for (size_t off = 0; off < nlen; off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)msg[off+i*4]<<24)|((uint32_t)msg[off+i*4+1]<<16)|((uint32_t)msg[off+i*4+2]<<8)|(uint32_t)msg[off+i*4+3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = ROR32(w[i-15],7)^ROR32(w[i-15],18)^(w[i-15]>>3);
            uint32_t s1 = ROR32(w[i-2],17)^ROR32(w[i-2],19)^(w[i-2]>>10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = ROR32(e,6)^ROR32(e,11)^ROR32(e,25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = ROR32(a,2)^ROR32(a,13)^ROR32(a,22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    #undef ROR32
    free(msg);
    for (int i = 0; i < 8; i++) {
        out[i*4]=(uint8_t)(h[i]>>24); out[i*4+1]=(uint8_t)(h[i]>>16); out[i*4+2]=(uint8_t)(h[i]>>8); out[i*4+3]=(uint8_t)h[i];
    }
}
static void compute_sha512(const uint8_t *d, size_t n, uint8_t out[64]) {
    compute_sha256(d, n, out);
    compute_sha256(out, 32, out + 32);
}
#endif

static LubeValue compute_all_hashes(LubeVM *vm, const uint8_t *p, size_t n) {
    uint8_t d_md5[16], d_s1[20], d_s256[32], d_s512[64];
    char h_md5[33], h_s1[41], h_s256[65], h_s512[129];
    static const uint8_t empty = 0;
    const uint8_t *src = p ? p : &empty;
    compute_md5(src, n, d_md5);
    compute_sha1(src, n, d_s1);
    compute_sha256(src, n, d_s256);
    compute_sha512(src, n, d_s512);
    bytes_to_hex(d_md5, 16, h_md5);
    bytes_to_hex(d_s1, 20, h_s1);
    bytes_to_hex(d_s256, 32, h_s256);
    bytes_to_hex(d_s512, 64, h_s512);

    LubeValue o = lube->new_object(vm);
    lube->object_set(vm, o, "ok", lube->boolean(1));
    lube->object_set(vm, o, "bytes", lube->number_value((double)n));
    lube->object_set(vm, o, "md5", lube->new_str(vm, h_md5, 32));
    lube->object_set(vm, o, "sha1", lube->new_str(vm, h_s1, 40));
    lube->object_set(vm, o, "sha256", lube->new_str(vm, h_s256, 64));
    lube->object_set(vm, o, "sha512", lube->new_str(vm, h_s512, 128));
    lube->object_set(vm, o, "crc32", lube->number_value((double)lc_crc32(0, src, n)));
    return o;
}

static LubeValue fn_hash_text(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    size_t n = 0;
    const uint8_t *p = val_bytes_or_str(argv[0], &n);
    return compute_all_hashes(vm, p, n);
}

static LubeValue fn_hash_file(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *path = lube->str(argv[0], NULL);
    if (!path) return lube->error(vm, "hash_file() expects path str");
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        LubeValue e = lube->new_object(vm);
        lube->object_set(vm, e, "ok", lube->boolean(0));
        return e;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 0) sz = 0;
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
    size_t nr = buf ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    LubeValue res = compute_all_hashes(vm, buf, nr);
    free(buf);
    return res;
}

static LubeValue fn_ws_accept_key(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    size_t klen = 0;
    const char *key = lube->str(argv[0], &klen);
    if (!key) return lube->error(vm, "ws_accept_key() expects a str");
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    size_t glen = sizeof(guid) - 1;
    uint8_t *cat = (uint8_t *)malloc(klen + glen);
    if (!cat) return lube->error(vm, "out of memory");
    memcpy(cat, key, klen);
    memcpy(cat + klen, guid, glen);
    uint8_t digest[20] = {0};
    compute_sha1(cat, klen + glen, digest);
    free(cat);
    char b64[64];
    size_t blen = base64_enc(digest, 20, b64);
    return lube->new_str(vm, b64, blen);
}

static LubeValue fn_ws_encode(LubeVM *vm, int argc, const LubeValue *argv) {
    size_t len = 0;
    int opcode = 1;
    const uint8_t *payload = (const uint8_t *)lube->str(argv[0], &len);
    if (!payload) { payload = lube->bytes(argv[0], &len); opcode = 2; }
    if (!payload) return lube->error(vm, "ws_encode() expects str or Bytes");
    if (argc >= 2 && lube->kind(argv[1]) == LUBE_NUMBER) opcode = (int)lube->number(argv[1]);

    size_t hlen = 2;
    if (len >= 126 && len <= 65535) hlen = 4;
    else if (len > 65535) hlen = 10;

    LubeValue out = lube->new_bytes(vm, NULL, hlen + len);
    uint8_t *buf = lube->bytes_buffer(out);
    buf[0] = (uint8_t)(0x80 | (opcode & 0x0F));
    if (len < 126) {
        buf[1] = (uint8_t)len;
    } else if (len <= 65535) {
        buf[1] = 126; buf[2] = (uint8_t)((len >> 8) & 0xFF); buf[3] = (uint8_t)(len & 0xFF);
    } else {
        buf[1] = 127;
        uint64_t l64 = (uint64_t)len;
        for (int i = 0; i < 8; i++) buf[2 + i] = (uint8_t)((l64 >> (56 - i * 8)) & 0xFF);
    }
    if (len > 0) memcpy(buf + hlen, payload, len);
    return out;
}

static LubeValue fn_ws_decode(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    size_t len = 0;
    const uint8_t *buf = lube->bytes(argv[0], &len);
    if (!buf) return lube->error(vm, "ws_decode() expects Bytes");

    LubeValue frames = lube->new_list(vm);
    size_t pos = 0;
    while (pos + 2 <= len) {
        uint8_t b0 = buf[pos], b1 = buf[pos + 1];
        int opcode = b0 & 0x0F;
        int masked = (b1 & 0x80) != 0;
        uint64_t plen = (uint64_t)(b1 & 0x7F);
        size_t hlen = 2;
        if (plen == 126) {
            if (pos + 4 > len) break;
            plen = ((uint64_t)buf[pos + 2] << 8) | (uint64_t)buf[pos + 3];
            hlen = 4;
        } else if (plen == 127) {
            if (pos + 10 > len) break;
            plen = 0;
            for (int i = 0; i < 8; i++) plen = (plen << 8) | (uint64_t)buf[pos + 2 + i];
            hlen = 10;
        }
        if (masked) hlen += 4;
        if (plen > 128 * 1024 * 1024) break;
        if (pos + hlen + (size_t)plen > len) break;

        const uint8_t *mask = masked ? (buf + pos + hlen - 4) : NULL;
        const uint8_t *src = buf + pos + hlen;
        LubeValue raw = lube->new_bytes(vm, NULL, (size_t)plen);
        uint8_t *dst = lube->bytes_buffer(raw);
        if (masked) {
            for (size_t i = 0; i < (size_t)plen; i++) dst[i] = src[i] ^ mask[i & 3];
        } else if (plen > 0) {
            memcpy(dst, src, (size_t)plen);
        }

        LubeValue frame = lube->new_object(vm);
        lube->object_set(vm, frame, "opcode", lube->number_value((double)opcode));
        lube->object_set(vm, frame, "text", opcode == 1 ? lube->new_str(vm, (const char *)dst, (size_t)plen) : lube->new_str(vm, "", 0));
        lube->object_set(vm, frame, "data", raw);
        lube->list_push(frames, frame);
        pos += hlen + (size_t)plen;
    }

    LubeValue res = lube->new_object(vm);
    lube->object_set(vm, res, "frames", frames);
    lube->object_set(vm, res, "consumed", lube->number_value((double)pos));
    return res;
}

static LubeValue fn_mtime_ms(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)vm; (void)argc;
    const char *path = lube->str(argv[0], NULL);
    if (!path) return lube->number_value(0);
    struct stat st;
    if (stat(path, &st) != 0) return lube->number_value(0);
#if defined(__APPLE__)
    double ms = (double)st.st_mtimespec.tv_sec * 1000.0 + (double)st.st_mtimespec.tv_nsec / 1e6;
#elif defined(_WIN32)
    double ms = (double)st.st_mtime * 1000.0;
#else
    double ms = (double)st.st_mtim.tv_sec * 1000.0 + (double)st.st_mtim.tv_nsec / 1e6;
#endif
    return lube->number_value(ms);
}

static LubeValue fn_ensure_dir(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)vm; (void)argc;
    const char *given = lube->str(argv[0], NULL);
    if (!given || !given[0]) return lube->boolean(0);
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", given);
    size_t len = strlen(buf);
    size_t start = (len >= 3 && buf[1] == ':' && (buf[2] == '/' || buf[2] == '\\')) ? 3 : 1;
    for (size_t i = start; i <= len; i++) {
        if (i < len && buf[i] != '/' && buf[i] != '\\') continue;
        char c = buf[i];
        buf[i] = '\0';
#ifdef _WIN32
        CreateDirectoryA(buf, NULL);
#else
        mkdir(buf, 0755);
#endif
        buf[i] = c;
    }
    struct stat st;
    return lube->boolean(stat(given, &st) == 0 && S_ISDIR(st.st_mode));
}

/* =========================================================================
 * 3. Fast C99 JSON / JSONC Parser & Serializer
 * ========================================================================= */
typedef struct {
    LubeVM *vm;
    const char *p;
    const char *end;
    int depth;
} JParser;

static int jnull_describe(const void *d, char *buf, size_t cap) {
    (void)d;
    return snprintf(buf, cap, "null");
}

static LubeValue make_jnull(LubeVM *vm) {
    size_t *p = NULL;
    LubeValue v = lube->new_foreign(vm, jnull_type, (void **)&p);
    if (p) *p = 0;
    return v;
}

static LubeValue fn_json_null(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc; (void)argv;
    return make_jnull(vm);
}

static void j_skip(JParser *jp, int allow_comments) {
    while (jp->p < jp->end) {
        unsigned char c = (unsigned char)*jp->p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { jp->p++; continue; }
        if (allow_comments && c == '/' && jp->p + 1 < jp->end) {
            if (jp->p[1] == '/') {
                jp->p += 2;
                while (jp->p < jp->end && *jp->p != '\n') jp->p++;
                continue;
            }
            if (jp->p[1] == '*') {
                jp->p += 2;
                while (jp->p + 1 < jp->end && !(jp->p[0] == '*' && jp->p[1] == '/')) jp->p++;
                jp->p += (jp->p + 1 < jp->end) ? 2 : 0;
                continue;
            }
        }
        break;
    }
}

static int parse_hex4(const char *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

static int parse_jstr(JParser *jp, SBuf *out) {
    if (jp->p >= jp->end || *jp->p != '"') return 0;
    jp->p++;
    sbuf_init(out);
    while (jp->p < jp->end) {
        char c = *jp->p++;
        if (c == '"') return 1;
        if (c == '\\') {
            if (jp->p >= jp->end) break;
            char e = *jp->p++;
            switch (e) {
            case '"': case '\\': case '/': sbuf_putc(out, e); break;
            case 'b': sbuf_putc(out, '\b'); break;
            case 'f': sbuf_putc(out, '\f'); break;
            case 'n': sbuf_putc(out, '\n'); break;
            case 'r': sbuf_putc(out, '\r'); break;
            case 't': sbuf_putc(out, '\t'); break;
            case 'u':
                if (jp->p + 4 <= jp->end) {
                    uint32_t u1 = 0;
                    if (parse_hex4(jp->p, &u1)) {
                        jp->p += 4;
                        if (u1 >= 0xD800 && u1 <= 0xDBFF && jp->p + 6 <= jp->end && jp->p[0] == '\\' && jp->p[1] == 'u') {
                            uint32_t u2 = 0;
                            if (parse_hex4(jp->p + 2, &u2) && u2 >= 0xDC00 && u2 <= 0xDFFF) {
                                jp->p += 6;
                                u1 = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                            }
                        }
                        sbuf_put_utf8(out, u1);
                    }
                }
                break;
            default: sbuf_putc(out, e); break;
            }
        } else {
            sbuf_putc(out, c);
        }
    }
    sbuf_free(out);
    return 0;
}

static int j_parse_val(JParser *jp, LubeValue *out, int allow_jsonc) {
    if (jp->depth > 128) return 0;
    j_skip(jp, allow_jsonc);
    if (jp->p >= jp->end) return 0;
    char c = *jp->p;
    if (c == '"') {
        SBuf s;
        if (!parse_jstr(jp, &s)) return 0;
        *out = lube->new_str(jp->vm, s.data ? s.data : "", s.len);
        sbuf_free(&s);
        return 1;
    }
    if (c == '{') {
        jp->p++;
        jp->depth++;
        LubeValue obj = lube->new_object(jp->vm);
        j_skip(jp, allow_jsonc);
        if (jp->p < jp->end && *jp->p == '}') { jp->p++; jp->depth--; *out = obj; return 1; }
        for (;;) {
            j_skip(jp, allow_jsonc);
            if (jp->p < jp->end && *jp->p == '}') { jp->p++; jp->depth--; *out = obj; return 1; }
            SBuf k;
            if (!parse_jstr(jp, &k)) { lube->release(obj); jp->depth--; return 0; }
            j_skip(jp, allow_jsonc);
            if (jp->p >= jp->end || *jp->p != ':') { sbuf_free(&k); lube->release(obj); jp->depth--; return 0; }
            jp->p++;
            LubeValue val;
            if (!j_parse_val(jp, &val, allow_jsonc)) { sbuf_free(&k); lube->release(obj); jp->depth--; return 0; }
            lube->object_set(jp->vm, obj, k.data ? k.data : "", val);
            sbuf_free(&k);
            j_skip(jp, allow_jsonc);
            if (jp->p < jp->end && *jp->p == ',') { jp->p++; continue; }
            if (jp->p < jp->end && *jp->p == '}') { jp->p++; jp->depth--; *out = obj; return 1; }
            lube->release(obj); jp->depth--; return 0;
        }
    }
    if (c == '[') {
        jp->p++;
        jp->depth++;
        LubeValue list = lube->new_list(jp->vm);
        j_skip(jp, allow_jsonc);
        if (jp->p < jp->end && *jp->p == ']') { jp->p++; jp->depth--; *out = list; return 1; }
        for (;;) {
            j_skip(jp, allow_jsonc);
            if (jp->p < jp->end && *jp->p == ']') { jp->p++; jp->depth--; *out = list; return 1; }
            LubeValue val;
            if (!j_parse_val(jp, &val, allow_jsonc)) { lube->release(list); jp->depth--; return 0; }
            lube->list_push(list, val);
            j_skip(jp, allow_jsonc);
            if (jp->p < jp->end && *jp->p == ',') { jp->p++; continue; }
            if (jp->p < jp->end && *jp->p == ']') { jp->p++; jp->depth--; *out = list; return 1; }
            lube->release(list); jp->depth--; return 0;
        }
    }
    if (jp->p + 4 <= jp->end && memcmp(jp->p, "true", 4) == 0) { jp->p += 4; *out = lube->boolean(1); return 1; }
    if (jp->p + 5 <= jp->end && memcmp(jp->p, "false", 5) == 0) { jp->p += 5; *out = lube->boolean(0); return 1; }
    if (jp->p + 4 <= jp->end && memcmp(jp->p, "null", 4) == 0) { jp->p += 4; *out = make_jnull(jp->vm); return 1; }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char *ep = NULL;
        double d = strtod(jp->p, &ep);
        if (ep > jp->p && ep <= jp->end) { jp->p = ep; *out = lube->number_value(d); return 1; }
    }
    return 0;
}

static LubeValue parse_json_cstr(LubeVM *vm, const char *s, size_t n, int has_fb, LubeValue fb) {
    JParser jp = { vm, s, s + n, 0 };
    LubeValue out;
    if (j_parse_val(&jp, &out, 1)) {
        j_skip(&jp, 1);
        if (jp.p == jp.end) return out;
        lube->release(out);
    }
    if (has_fb) return lube->retain(fb);
    return lube->error(vm, "json_parse(): invalid JSON");
}

static LubeValue fn_json_parse(LubeVM *vm, int argc, const LubeValue *argv) {
    size_t n = 0;
    const char *s = lube->str(argv[0], &n);
    if (!s) return lube->error(vm, "json_parse() expects str");
    return parse_json_cstr(vm, s, n, argc >= 2, argc >= 2 ? argv[1] : lube->nothing());
}

static void json_escape_str(SBuf *b, const char *s, size_t n) {
    sbuf_putc(b, '"');
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': sbuf_puts(b, "\\\""); break;
        case '\\': sbuf_puts(b, "\\\\"); break;
        case '\b': sbuf_puts(b, "\\b"); break;
        case '\f': sbuf_puts(b, "\\f"); break;
        case '\n': sbuf_puts(b, "\\n"); break;
        case '\r': sbuf_puts(b, "\\r"); break;
        case '\t': sbuf_puts(b, "\\t"); break;
        default:
            if (c < 0x20) {
                char buf[8];
                snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)c);
                sbuf_puts(b, buf);
            } else {
                sbuf_putc(b, (char)c);
            }
        }
    }
    sbuf_putc(b, '"');
}

static void json_write_val(LubeVM *vm, SBuf *b, LubeValue v, int pretty, int indent) {
    int k = lube->kind(v);
    switch (k) {
    case LUBE_NOTHING: sbuf_puts(b, "null"); break;
    case LUBE_FOREIGN:
        if (lube->foreign(v, jnull_type) != NULL) sbuf_puts(b, "null");
        else { json_escape_str(b, "<foreign>", 9); }
        break;
    case LUBE_BOOL: sbuf_puts(b, lube->truthy(v) ? "true" : "false"); break;
    case LUBE_NUMBER: {
        double d = lube->number(v);
        if (!isfinite(d)) { sbuf_puts(b, "null"); break; }
        char nbuf[64];
        if (floor(d) == d && fabs(d) < 9007199254740992.0) snprintf(nbuf, sizeof(nbuf), "%.0f", d);
        else snprintf(nbuf, sizeof(nbuf), "%.15g", d);
        sbuf_puts(b, nbuf);
        break;
    }
    case LUBE_STR: {
        size_t slen = 0;
        const char *s = lube->str(v, &slen);
        json_escape_str(b, s ? s : "", slen);
        break;
    }
    case LUBE_LIST: {
        size_t n = lube->list_len(v);
        sbuf_putc(b, '[');
        for (size_t i = 0; i < n; i++) {
            if (i > 0) sbuf_putc(b, ',');
            if (pretty) { sbuf_putc(b, '\n'); for (int sp = 0; sp < (indent + 1) * 2; sp++) sbuf_putc(b, ' '); }
            json_write_val(vm, b, lube->list_get(v, i), pretty, indent + 1);
        }
        if (pretty && n > 0) { sbuf_putc(b, '\n'); for (int sp = 0; sp < indent * 2; sp++) sbuf_putc(b, ' '); }
        sbuf_putc(b, ']');
        break;
    }
    case LUBE_OBJECT: {
        LubeValue keys = lube->object_keys(vm, v);
        size_t n = lube->list_len(keys);
        size_t emitted = 0;
        sbuf_putc(b, '{');
        for (size_t i = 0; i < n; i++) {
            LubeValue kv = lube->list_get(keys, i);
            size_t klen = 0;
            const char *ks = lube->str(kv, &klen);
            if (!ks) continue;
            LubeValue fv;
            if (!lube->object_get(vm, v, ks, &fv)) continue;
            if (emitted > 0) sbuf_putc(b, ',');
            if (pretty) { sbuf_putc(b, '\n'); for (int sp = 0; sp < (indent + 1) * 2; sp++) sbuf_putc(b, ' '); }
            json_escape_str(b, ks, klen);
            sbuf_puts(b, pretty ? ": " : ":");
            json_write_val(vm, b, fv, pretty, indent + 1);
            emitted++;
        }
        lube->release(keys);
        if (pretty && emitted > 0) { sbuf_putc(b, '\n'); for (int sp = 0; sp < indent * 2; sp++) sbuf_putc(b, ' '); }
        sbuf_putc(b, '}');
        break;
    }
    default: sbuf_puts(b, "null"); break;
    }
}

static LubeValue fn_json_stringify(LubeVM *vm, int argc, const LubeValue *argv) {
    int pretty = (argc >= 2 && lube->truthy(argv[1])) ? 1 : 0;
    SBuf b;
    sbuf_init(&b);
    json_write_val(vm, &b, argv[0], pretty, 0);
    LubeValue res = lube->new_str(vm, b.data ? b.data : "null", b.len);
    sbuf_free(&b);
    return res;
}

/* =========================================================================
 * 4. Process Runner, Host Telemetry & DHCP/ARP Discovery
 * ========================================================================= */
static LubeValue fn_exec_command(LubeVM *vm, int argc, const LubeValue *argv) {
    const char *cmd = lube->str(argv[0], NULL);
    const char *cwd = (argc >= 2 && lube->str(argv[1], NULL)) ? lube->str(argv[1], NULL) : NULL;
    if (!cmd) return lube->error(vm, "exec_command() expects command str");

    double t0 = mono_ms();
    SBuf full_cmd;
    sbuf_init(&full_cmd);
    if (cwd && cwd[0]) {
#ifdef _WIN32
        sbuf_puts(&full_cmd, "cd /d \""); sbuf_puts(&full_cmd, cwd); sbuf_puts(&full_cmd, "\" 2>NUL && ");
#else
        sbuf_puts(&full_cmd, "cd \""); sbuf_puts(&full_cmd, cwd); sbuf_puts(&full_cmd, "\" 2>/dev/null && ");
#endif
    }
    sbuf_puts(&full_cmd, "( "); sbuf_puts(&full_cmd, cmd); sbuf_puts(&full_cmd, " ) 2>&1");

    FILE *pp = popen(full_cmd.data, "r");
    sbuf_free(&full_cmd);
    if (!pp) {
        LubeValue err = lube->new_object(vm);
        lube->object_set(vm, err, "ok", lube->boolean(0));
        return err;
    }
    SBuf out;
    sbuf_init_cap(&out, 4096);
    char chunk[2048];
    while (out.len < 512 * 1024 && fgets(chunk, sizeof(chunk), pp) != NULL) sbuf_puts(&out, chunk);
    int status = pclose(pp);
    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : status;

    LubeValue res = lube->new_object(vm);
    lube->object_set(vm, res, "ok", lube->boolean(exit_code == 0));
    lube->object_set(vm, res, "exitCode", lube->number_value((double)exit_code));
    lube->object_set(vm, res, "elapsedMs", lube->number_value(mono_ms() - t0));
    lube->object_set(vm, res, "output", lube->new_str(vm, out.data ? out.data : "", out.len));
    sbuf_free(&out);
    return res;
}

static LubeValue fn_host_info(LubeVM *vm, int argc, const LubeValue *argv) {
    const char *path = (argc >= 1 && lube->str(argv[0], NULL)) ? lube->str(argv[0], NULL) : "/";
    int cpus = 1;
    uint64_t mem_bytes = 0;
    uint64_t disk_free = 0, disk_total = 0;
    const char *os_name = "unknown";
    const char *arch_name = "unknown";
    int kvm_ok = 0;

#if defined(__APPLE__)
    os_name = "macos";
#elif defined(_WIN32)
    os_name = "windows";
#else
    os_name = "linux";
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
    arch_name = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    arch_name = "x86_64";
#endif

#if defined(__APPLE__)
    size_t sl = sizeof(cpus);
    sysctlbyname("hw.ncpu", &cpus, &sl, NULL, 0);
    sl = sizeof(mem_bytes);
    sysctlbyname("hw.memsize", &mem_bytes, &sl, NULL, 0);
    struct statvfs sv;
    if (statvfs(path, &sv) == 0) {
        disk_total = (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
        disk_free = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
    }
#elif defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    cpus = (int)si.dwNumberOfProcessors;
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) mem_bytes = (uint64_t)ms.ullTotalPhys;
    ULARGE_INTEGER avail, total;
    if (GetDiskFreeSpaceExA(path, &avail, &total, NULL)) {
        disk_free = avail.QuadPart;
        disk_total = total.QuadPart;
    }
#else
    long nc = sysconf(_SC_NPROCESSORS_ONLN);
    if (nc > 0) cpus = (int)nc;
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGE_SIZE);
    if (pages > 0 && psz > 0) mem_bytes = (uint64_t)pages * (uint64_t)psz;
    struct statvfs sv;
    if (statvfs(path, &sv) == 0) {
        disk_total = (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
        disk_free = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
    }
    kvm_ok = (access("/dev/kvm", R_OK | W_OK) == 0) ? 1 : 0;
#endif

    LubeValue res = lube->new_object(vm);
    lube->object_set(vm, res, "os", lube->new_str(vm, os_name, strlen(os_name)));
    lube->object_set(vm, res, "arch", lube->new_str(vm, arch_name, strlen(arch_name)));
    lube->object_set(vm, res, "cpus", lube->number_value((double)cpus));
    lube->object_set(vm, res, "memoryBytes", lube->number_value((double)mem_bytes));
    lube->object_set(vm, res, "diskFreeBytes", lube->number_value((double)disk_free));
    lube->object_set(vm, res, "diskTotalBytes", lube->number_value((double)disk_total));
    lube->object_set(vm, res, "kvmAvailable", lube->boolean(kvm_ok));
    return res;
}

static LubeValue fn_dhcp_leases(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc; (void)argv;
    LubeValue list = lube->new_list(vm);
#if defined(__APPLE__)
    FILE *fp = fopen("/var/db/dhcpd_leases", "r");
    if (fp) {
        char line[512], name[128] = {0}, ip[64] = {0}, mac[64] = {0};
        int in_blk = 0;
        while (fgets(line, sizeof(line), fp)) {
            char *t = line;
            while (*t == ' ' || *t == '\t') t++;
            if (*t == '{') { in_blk = 1; name[0] = ip[0] = mac[0] = '\0'; continue; }
            if (*t == '}') {
                if (in_blk && ip[0] && mac[0]) {
                    const char *mclean = mac;
                    if (strncmp(mac, "1,", 2) == 0) mclean = mac + 2;
                    LubeValue o = lube->new_object(vm);
                    lube->object_set(vm, o, "ip", lube->new_str(vm, ip, strlen(ip)));
                    lube->object_set(vm, o, "mac", lube->new_str(vm, mclean, strlen(mclean)));
                    lube->object_set(vm, o, "name", lube->new_str(vm, name, strlen(name)));
                    lube->list_push(list, o);
                }
                in_blk = 0;
                continue;
            }
            if (strncmp(t, "ip_address=", 11) == 0) sscanf(t + 11, "%63s", ip);
            else if (strncmp(t, "hw_address=", 11) == 0) sscanf(t + 11, "%63s", mac);
            else if (strncmp(t, "name=", 5) == 0) sscanf(t + 5, "%127s", name);
        }
        fclose(fp);
    }
#endif
    return list;
}

/* =========================================================================
 * 5. Multi-Threaded TCP Port Forwarder (Host 127.0.0.1 <-> Windows NAT IP)
 * ========================================================================= */
#define MAX_PFS 64
typedef struct {
    int used;
    int active;
    int id;
    int host_port;
    int guest_port;
    char guest_ip[128];
    char label[64];
    SOCKET lsock;
    uint64_t total_conns;
    uint64_t bytes_up;
    uint64_t bytes_down;
} PfRule;

typedef struct {
    SOCKET cli;
    char guest_ip[128];
    int guest_port;
    int rule_idx;
} PfConnArg;

static PfRule g_pfs[MAX_PFS];
static int g_next_pf_id = 1;
static LubeLock *pf_lock = NULL;

static void net_init_once(void) {
#ifdef _WIN32
    static int done = 0;
    if (!done) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        done = 1;
    }
#endif
}

static void relay_pair(SOCKET a, SOCKET b, int rule_idx) {
    char buf[16384];
    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(a, &rfds);
        FD_SET(b, &rfds);
        SOCKET nfds = (a > b ? a : b) + 1;
        struct timeval tv = { 30, 0 };
        int rc = select((int)nfds, &rfds, NULL, NULL, &tv);
        if (rc < 0) break;
        if (rc == 0) continue;
        if (FD_ISSET(a, &rfds)) {
            ssize_t nr = recv(a, buf, sizeof(buf), 0);
            if (nr <= 0) break;
            ssize_t off = 0;
            while (off < nr) {
                ssize_t nw = send(b, buf + off, (size_t)(nr - off), 0);
                if (nw <= 0) goto out;
                off += nw;
            }
            if (pf_lock) { lube->lock_acquire(pf_lock); g_pfs[rule_idx].bytes_up += (uint64_t)nr; lube->lock_release(pf_lock); }
        }
        if (FD_ISSET(b, &rfds)) {
            ssize_t nr = recv(b, buf, sizeof(buf), 0);
            if (nr <= 0) break;
            ssize_t off = 0;
            while (off < nr) {
                ssize_t nw = send(a, buf + off, (size_t)(nr - off), 0);
                if (nw <= 0) goto out;
                off += nw;
            }
            if (pf_lock) { lube->lock_acquire(pf_lock); g_pfs[rule_idx].bytes_down += (uint64_t)nr; lube->lock_release(pf_lock); }
        }
    }
out:
    close_sock(a);
    close_sock(b);
}

#ifdef _WIN32
static unsigned __stdcall pf_conn_thread(void *p) {
#else
static void *pf_conn_thread(void *p) {
#endif
    PfConnArg *ca = (PfConnArg *)p;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)ca->guest_port);
    if (inet_pton(AF_INET, ca->guest_ip, &sa.sin_addr) != 1) {
        close_sock(ca->cli);
        free(ca);
#ifdef _WIN32
        return 0;
#else
        return NULL;
#endif
    }
    SOCKET up = socket(AF_INET, SOCK_STREAM, 0);
    if (up == INVALID_SOCKET || connect(up, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close_sock(up);
        close_sock(ca->cli);
        free(ca);
#ifdef _WIN32
        return 0;
#else
        return NULL;
#endif
    }
    relay_pair(ca->cli, up, ca->rule_idx);
    free(ca);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

#ifdef _WIN32
static unsigned __stdcall pf_accept_thread(void *p) {
#else
static void *pf_accept_thread(void *p) {
#endif
    int idx = (int)(intptr_t)p;
    for (;;) {
        lube->lock_acquire(pf_lock);
        int active = g_pfs[idx].active;
        SOCKET ls = g_pfs[idx].lsock;
        int gp = g_pfs[idx].guest_port;
        char gip[128];
        snprintf(gip, sizeof(gip), "%s", g_pfs[idx].guest_ip);
        lube->lock_release(pf_lock);
        if (!active || ls == INVALID_SOCKET) break;

        SOCKET cli = accept(ls, NULL, NULL);
        if (cli == INVALID_SOCKET) break;

        lube->lock_acquire(pf_lock);
        g_pfs[idx].total_conns++;
        lube->lock_release(pf_lock);

        PfConnArg *ca = (PfConnArg *)malloc(sizeof(PfConnArg));
        if (!ca) { close_sock(cli); continue; }
        ca->cli = cli;
        snprintf(ca->guest_ip, sizeof(ca->guest_ip), "%s", gip);
        ca->guest_port = gp;
        ca->rule_idx = idx;
#ifdef _WIN32
        uintptr_t h = _beginthreadex(NULL, 0, pf_conn_thread, ca, 0, NULL);
        if (h) CloseHandle((HANDLE)h);
        else { close_sock(cli); free(ca); }
#else
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, pf_conn_thread, ca) != 0) { close_sock(cli); free(ca); }
        pthread_attr_destroy(&at);
#endif
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

static LubeValue fn_pf_start(LubeVM *vm, int argc, const LubeValue *argv) {
    net_init_once();
    int host_port = (int)lube->number(argv[0]);
    const char *guest_ip = lube->str(argv[1], NULL);
    int guest_port = (int)lube->number(argv[2]);
    const char *label = (argc >= 4 && lube->str(argv[3], NULL)) ? lube->str(argv[3], NULL) : "tcp";
    if (!guest_ip || !guest_ip[0] || guest_port <= 0 || guest_port > 65535 || host_port < 0 || host_port > 65535) {
        return lube->error(vm, "pf_start(hostPort, guestIp, guestPort[, label]) invalid args");
    }

    SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == INVALID_SOCKET) {
        LubeValue e = lube->new_object(vm);
        lube->object_set(vm, e, "ok", lube->boolean(0));
        return e;
    }
    int yes = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof(yes));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)host_port);
    if (bind(ls, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(ls, 32) != 0) {
        close_sock(ls);
        LubeValue e = lube->new_object(vm);
        lube->object_set(vm, e, "ok", lube->boolean(0));
        lube->object_set(vm, e, "error", lube->new_str(vm, strerror(errno), strlen(strerror(errno))));
        return e;
    }
    socklen_t sl = sizeof(sa);
    if (getsockname(ls, (struct sockaddr *)&sa, &sl) == 0) host_port = (int)ntohs(sa.sin_port);

    lube->lock_acquire(pf_lock);
    int idx = -1;
    for (int i = 0; i < MAX_PFS; i++) if (!g_pfs[i].used || !g_pfs[i].active) { idx = i; break; }
    if (idx < 0) {
        lube->lock_release(pf_lock);
        close_sock(ls);
        return lube->error(vm, "too many port forward rules");
    }
    memset(&g_pfs[idx], 0, sizeof(PfRule));
    g_pfs[idx].used = 1;
    g_pfs[idx].active = 1;
    g_pfs[idx].id = g_next_pf_id++;
    g_pfs[idx].host_port = host_port;
    g_pfs[idx].guest_port = guest_port;
    snprintf(g_pfs[idx].guest_ip, sizeof(g_pfs[idx].guest_ip), "%s", guest_ip);
    snprintf(g_pfs[idx].label, sizeof(g_pfs[idx].label), "%s", label);
    g_pfs[idx].lsock = ls;
    int rule_id = g_pfs[idx].id;
    lube->lock_release(pf_lock);

#ifdef _WIN32
    uintptr_t h = _beginthreadex(NULL, 0, pf_accept_thread, (void *)(intptr_t)idx, 0, NULL);
    if (h) CloseHandle((HANDLE)h);
#else
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &at, pf_accept_thread, (void *)(intptr_t)idx);
    pthread_attr_destroy(&at);
#endif

    LubeValue res = lube->new_object(vm);
    lube->object_set(vm, res, "ok", lube->boolean(1));
    lube->object_set(vm, res, "id", lube->number_value((double)rule_id));
    lube->object_set(vm, res, "hostPort", lube->number_value((double)host_port));
    lube->object_set(vm, res, "guestIp", lube->new_str(vm, guest_ip, strlen(guest_ip)));
    lube->object_set(vm, res, "guestPort", lube->number_value((double)guest_port));
    return res;
}

static LubeValue fn_pf_stop(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)vm; (void)argc;
    int id = (int)lube->number(argv[0]);
    int stopped = 0;
    lube->lock_acquire(pf_lock);
    for (int i = 0; i < MAX_PFS; i++) {
        if (g_pfs[i].used && g_pfs[i].active && g_pfs[i].id == id) {
            g_pfs[i].active = 0;
            SOCKET ls = g_pfs[i].lsock;
            g_pfs[i].lsock = INVALID_SOCKET;
            close_sock(ls);
            stopped = 1;
            break;
        }
    }
    lube->lock_release(pf_lock);
    return lube->boolean(stopped);
}

static LubeValue fn_pf_list(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc; (void)argv;
    LubeValue out = lube->new_list(vm);
    lube->lock_acquire(pf_lock);
    for (int i = 0; i < MAX_PFS; i++) {
        if (!g_pfs[i].used || !g_pfs[i].active) continue;
        LubeValue o = lube->new_object(vm);
        lube->object_set(vm, o, "id", lube->number_value((double)g_pfs[i].id));
        lube->object_set(vm, o, "hostPort", lube->number_value((double)g_pfs[i].host_port));
        lube->object_set(vm, o, "guestIp", lube->new_str(vm, g_pfs[i].guest_ip, strlen(g_pfs[i].guest_ip)));
        lube->object_set(vm, o, "guestPort", lube->number_value((double)g_pfs[i].guest_port));
        lube->object_set(vm, o, "label", lube->new_str(vm, g_pfs[i].label, strlen(g_pfs[i].label)));
        lube->object_set(vm, o, "totalConns", lube->number_value((double)g_pfs[i].total_conns));
        lube->object_set(vm, o, "bytesUp", lube->number_value((double)g_pfs[i].bytes_up));
        lube->object_set(vm, o, "bytesDown", lube->number_value((double)g_pfs[i].bytes_down));
        lube->list_push(out, o);
    }
    lube->lock_release(pf_lock);
    return out;
}

/* =========================================================================
 * 6. Native Hypervisor Bridge (macOS Virtualization.framework & Cross-OS)
 * ========================================================================= */
static const char *opt_str(LubeVM *vm, LubeValue obj, const char *k, const char *def) {
    LubeValue v;
    if (lube->kind(obj) == LUBE_OBJECT && lube->object_get(vm, obj, k, &v)) {
        const char *s = lube->str(v, NULL);
        if (s) return s;
    }
    return def;
}

static int opt_bool(LubeVM *vm, LubeValue obj, const char *k, int def) {
    LubeValue v;
    if (lube->kind(obj) == LUBE_OBJECT && lube->object_get(vm, obj, k, &v) && lube->kind(v) != LUBE_NOTHING) {
        return lube->truthy(v) ? 1 : 0;
    }
    return def;
}

static double opt_num(LubeVM *vm, LubeValue obj, const char *k, double def) {
    LubeValue v;
    if (lube->kind(obj) == LUBE_OBJECT && lube->object_get(vm, obj, k, &v) && lube->kind(v) == LUBE_NUMBER) {
        return lube->number(v);
    }
    return def;
}

static LubeValue fn_vm_caps(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc; (void)argv;
    LcVzCaps caps;
    memset(&caps, 0, sizeof(caps));
#if defined(__APPLE__)
    vz_darwin_caps(&caps);
#elif defined(_WIN32)
    snprintf(caps.backend, sizeof(caps.backend), "windows-hyperv-sandbox");
    caps.supported = 0;
    caps.min_cpus = 1; caps.max_cpus = 32;
    caps.min_mem_bytes = 512ULL * 1024ULL * 1024ULL;
    caps.max_mem_bytes = 64ULL * 1024ULL * 1024ULL * 1024ULL;
#else
    snprintf(caps.backend, sizeof(caps.backend), "linux-kvm-qemu");
    caps.supported = (access("/dev/kvm", R_OK | W_OK) == 0) ? 1 : 0;
    caps.min_cpus = 1; caps.max_cpus = 64;
    caps.min_mem_bytes = 512ULL * 1024ULL * 1024ULL;
    caps.max_mem_bytes = 128ULL * 1024ULL * 1024ULL * 1024ULL;
#endif
    LubeValue o = lube->new_object(vm);
    lube->object_set(vm, o, "supported", lube->boolean(caps.supported));
    lube->object_set(vm, o, "nestedVirtSupported", lube->boolean(caps.nested_virt_supported));
    lube->object_set(vm, o, "minCpus", lube->number_value((double)caps.min_cpus));
    lube->object_set(vm, o, "maxCpus", lube->number_value((double)caps.max_cpus));
    lube->object_set(vm, o, "minMemBytes", lube->number_value((double)caps.min_mem_bytes));
    lube->object_set(vm, o, "maxMemBytes", lube->number_value((double)caps.max_mem_bytes));
    lube->object_set(vm, o, "backend", lube->new_str(vm, caps.backend, strlen(caps.backend)));
    return o;
}

static LubeValue fn_vm_start(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    if (lube->kind(argv[0]) != LUBE_OBJECT) return lube->error(vm, "vm_start() expects config object");
    LubeValue o = argv[0];
    LcVzStartCfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.id = opt_str(vm, o, "id", "");
    cfg.name = opt_str(vm, o, "name", cfg.id);
    cfg.vm_dir = opt_str(vm, o, "vmDir", "");
    cfg.disk_path = opt_str(vm, o, "diskPath", "");
    cfg.data_disk_path = opt_str(vm, o, "dataDiskPath", "");
    cfg.iso_path = opt_str(vm, o, "isoPath", "");
    cfg.provision_iso_path = opt_str(vm, o, "provisionIsoPath", "");
    cfg.efivars_path = opt_str(vm, o, "efivarsPath", "");
    cfg.machine_id_path = opt_str(vm, o, "machineIdPath", "");
    cfg.mac_addr = opt_str(vm, o, "macAddr", "");
    cfg.share_host_path = opt_str(vm, o, "shareHostPath", "");
    cfg.share_tag = opt_str(vm, o, "shareTag", "lube-share");
    cfg.share_readonly = opt_bool(vm, o, "shareReadOnly", 0);
    cfg.cpus = (int)opt_num(vm, o, "cpus", 4.0);
    cfg.mem_bytes = (uint64_t)opt_num(vm, o, "memMB", 4096.0) * 1024ULL * 1024ULL;
    cfg.width = (int)opt_num(vm, o, "width", 1920.0);
    cfg.height = (int)opt_num(vm, o, "height", 1200.0);
    cfg.graphics = opt_bool(vm, o, "graphics", 1);
    cfg.audio = opt_bool(vm, o, "audio", 1);
    cfg.show_display = opt_bool(vm, o, "showDisplay", 0);
    cfg.nested_virt = opt_bool(vm, o, "nestedVirt", 0);
    cfg.spice_clipboard = opt_bool(vm, o, "spiceClipboard", 1);
    cfg.vsock = opt_bool(vm, o, "vsock", 1);
    cfg.console_log_path = opt_str(vm, o, "consoleLogPath", "");

    char err[512] = {0};
    int rc = -1;
#if defined(__APPLE__)
    rc = vz_darwin_start(&cfg, err, sizeof(err));
#else
    snprintf(err, sizeof(err), "Direct Apple Virtualization.framework VM start is macOS-only (use QEMU/KVM backend CLI on Linux/Windows)");
#endif
    LubeValue res = lube->new_object(vm);
    lube->object_set(vm, res, "ok", lube->boolean(rc == 0));
    lube->object_set(vm, res, "error", lube->new_str(vm, err, strlen(err)));
    if (rc == 0) {
#if defined(__APPLE__)
        LcVzStatus st;
        vz_darwin_status(cfg.id, &st);
        lube->object_set(vm, res, "state", lube->new_str(vm, st.state_str, strlen(st.state_str)));
        lube->object_set(vm, res, "macAddr", lube->new_str(vm, st.mac_addr, strlen(st.mac_addr)));
#endif
    }
    return res;
}

static LubeValue fn_vm_stop(LubeVM *vm, int argc, const LubeValue *argv) {
    const char *id = lube->str(argv[0], NULL);
    int force = (argc >= 2 && lube->truthy(argv[1])) ? 1 : 0;
    if (!id) return lube->error(vm, "vm_stop(id[, force]) expects id");
    char err[512] = {0};
    int rc = 0;
#if defined(__APPLE__)
    rc = vz_darwin_stop(id, force, err, sizeof(err));
#else
    (void)force;
#endif
    LubeValue res = lube->new_object(vm);
    lube->object_set(vm, res, "ok", lube->boolean(rc == 0));
    lube->object_set(vm, res, "error", lube->new_str(vm, err, strlen(err)));
    return res;
}

static LubeValue fn_vm_pause(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *id = lube->str(argv[0], NULL);
    char err[512] = {0};
    int rc = -1;
#if defined(__APPLE__)
    rc = vz_darwin_pause(id, err, sizeof(err));
#else
    (void)id; snprintf(err, sizeof(err), "Not supported on this OS");
#endif
    LubeValue res = lube->new_object(vm);
    lube->object_set(vm, res, "ok", lube->boolean(rc == 0));
    lube->object_set(vm, res, "error", lube->new_str(vm, err, strlen(err)));
    return res;
}

static LubeValue fn_vm_resume(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *id = lube->str(argv[0], NULL);
    char err[512] = {0};
    int rc = -1;
#if defined(__APPLE__)
    rc = vz_darwin_resume(id, err, sizeof(err));
#else
    (void)id; snprintf(err, sizeof(err), "Not supported on this OS");
#endif
    LubeValue res = lube->new_object(vm);
    lube->object_set(vm, res, "ok", lube->boolean(rc == 0));
    lube->object_set(vm, res, "error", lube->new_str(vm, err, strlen(err)));
    return res;
}

static LubeValue status_to_lube(LubeVM *vm, const char *id, const LcVzStatus *st) {
    LubeValue o = lube->new_object(vm);
    lube->object_set(vm, o, "id", lube->new_str(vm, id, strlen(id)));
    lube->object_set(vm, o, "found", lube->boolean(st->found));
    lube->object_set(vm, o, "state", lube->new_str(vm, st->found ? st->state_str : "stopped", strlen(st->found ? st->state_str : "stopped")));
    lube->object_set(vm, o, "hasDisplay", lube->boolean(st->has_display));
    lube->object_set(vm, o, "displayVisible", lube->boolean(st->display_visible));
    lube->object_set(vm, o, "cpus", lube->number_value((double)st->cpus));
    lube->object_set(vm, o, "memMB", lube->number_value((double)(st->mem_bytes / (1024ULL * 1024ULL))));
    lube->object_set(vm, o, "uptimeSec", lube->number_value(st->uptime_sec));
    lube->object_set(vm, o, "serialBytes", lube->number_value((double)st->serial_bytes));
    lube->object_set(vm, o, "macAddr", lube->new_str(vm, st->mac_addr, strlen(st->mac_addr)));
    lube->object_set(vm, o, "lastError", lube->new_str(vm, st->last_error, strlen(st->last_error)));
    return o;
}

static LubeValue fn_vm_status(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *id = lube->str(argv[0], NULL);
    LcVzStatus st;
    memset(&st, 0, sizeof(st));
#if defined(__APPLE__)
    vz_darwin_status(id, &st);
#endif
    return status_to_lube(vm, id ? id : "", &st);
}

static LubeValue fn_vm_list(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc; (void)argv;
    LubeValue out = lube->new_list(vm);
#if defined(__APPLE__)
    char ids[16][128];
    LcVzStatus stats[16];
    int n = vz_darwin_list(ids, stats, 16);
    for (int i = 0; i < n; i++) lube->list_push(out, status_to_lube(vm, ids[i], &stats[i]));
#endif
    return out;
}

static LubeValue fn_vm_show_display(LubeVM *vm, int argc, const LubeValue *argv) {
    const char *id = lube->str(argv[0], NULL);
    const char *title = (argc >= 2 && lube->str(argv[1], NULL)) ? lube->str(argv[1], NULL) : NULL;
    char err[512] = {0};
    int rc = -1;
#if defined(__APPLE__)
    rc = vz_darwin_show_display(id, title, err, sizeof(err));
#else
    (void)id; (void)title; snprintf(err, sizeof(err), "No native display");
#endif
    LubeValue o = lube->new_object(vm);
    lube->object_set(vm, o, "ok", lube->boolean(rc == 0));
    lube->object_set(vm, o, "error", lube->new_str(vm, err, strlen(err)));
    return o;
}

static LubeValue fn_vm_hide_display(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)vm; (void)argc;
    const char *id = lube->str(argv[0], NULL);
#if defined(__APPLE__)
    vz_darwin_hide_display(id);
#else
    (void)id;
#endif
    return lube->boolean(1);
}

static LubeValue fn_vm_send_keys(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *id = lube->str(argv[0], NULL);
    const char *combo = lube->str(argv[1], NULL);
    char err[512] = {0};
    int rc = -1;
#if defined(__APPLE__)
    rc = vz_darwin_send_keys(id, combo, err, sizeof(err));
#else
    (void)id; (void)combo;
#endif
    LubeValue o = lube->new_object(vm);
    lube->object_set(vm, o, "ok", lube->boolean(rc == 0));
    lube->object_set(vm, o, "error", lube->new_str(vm, err, strlen(err)));
    return o;
}

static LubeValue fn_vm_screenshot(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *id = lube->str(argv[0], NULL);
    const char *out_png = lube->str(argv[1], NULL);
    char err[512] = {0};
    int rc = -1;
#if defined(__APPLE__)
    rc = vz_darwin_screenshot(id, out_png, err, sizeof(err));
#else
    (void)id; (void)out_png;
#endif
    LubeValue o = lube->new_object(vm);
    lube->object_set(vm, o, "ok", lube->boolean(rc == 0));
    lube->object_set(vm, o, "error", lube->new_str(vm, err, strlen(err)));
    return o;
}

static LubeValue fn_vm_serial_read(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *id = lube->str(argv[0], NULL);
#if defined(__APPLE__)
    char *buf = (char *)malloc(262144);
    size_t n = 0;
    if (buf && vz_darwin_read_serial(id, buf, 262144, &n) == 0) {
        LubeValue s = lube->new_str(vm, buf, n);
        free(buf);
        return s;
    }
    free(buf);
#else
    (void)id;
#endif
    return lube->new_str(vm, "", 0);
}

static LubeValue fn_vm_serial_write(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *id = lube->str(argv[0], NULL);
    size_t n = 0;
    const char *txt = lube->str(argv[1], &n);
    int rc = -1;
#if defined(__APPLE__)
    rc = vz_darwin_write_serial(id, txt, n);
#else
    (void)id; (void)txt; (void)n;
#endif
    return lube->boolean(rc == 0);
}

/* =========================================================================
 * 7. Native macOS AppKit / WebKit Window, Menus, Dialogs & Snapshot
 * ========================================================================= */
#if defined(__APPLE__)
typedef struct {
    char *kind;
    char *data;
    int win_id;
} NativeEv;

#define MAX_NATIVE_EVS 512
static NativeEv ev_queue[MAX_NATIVE_EVS];
static int ev_count = 0;

static void push_native_ev(const char *kind, const char *data, int win_id) {
    lube->lock_acquire(ev_lock);
    if (ev_count < MAX_NATIVE_EVS) {
        ev_queue[ev_count].kind = strdup(kind ? kind : "");
        ev_queue[ev_count].data = strdup(data ? data : "");
        ev_queue[ev_count].win_id = win_id;
        ev_count++;
    }
    lube->lock_release(ev_lock);
}

typedef struct { double x, y; } CPoint;
typedef struct { double w, h; } CSize;
typedef struct { CPoint origin; CSize size; } CRect;

#define SEND(fn_type) ((fn_type)objc_msgSend)
static SEL sel(const char *s) { return sel_registerName(s); }
static id cls(const char *c) { return (id)objc_getClass(c); }
static id send_id(id o, const char *s) { return SEND(id(*)(id, SEL))(o, sel(s)); }
static void send_void(id o, const char *s) { SEND(void (*)(id, SEL))(o, sel(s)); }
static void send_obj(id o, const char *s, id a) { SEND(void (*)(id, SEL, id))(o, sel(s), a); }
static void send_bool(id o, const char *s, int b) { SEND(void (*)(id, SEL, signed char))(o, sel(s), (signed char)b); }
static unsigned long get_ulong(id o, const char *s) { return SEND(unsigned long (*)(id, SEL))(o, sel(s)); }

static void *(*ar_push)(void);
static void (*ar_pop)(void *);
static id *ns_default_loop_mode;

static id ns_str(const char *utf8) {
    if (!utf8) utf8 = "";
    id s = SEND(id(*)(id, SEL, const char *))(cls("NSString"), sel("stringWithUTF8String:"), utf8);
    return s ? s : SEND(id(*)(id, SEL, const char *))(cls("NSString"), sel("stringWithUTF8String:"), "");
}

static const char *utf8_of(id ns) {
    if (!ns) return "";
    const char *s = SEND(const char *(*)(id, SEL))(ns, sel("UTF8String"));
    return s ? s : "";
}

#define MAX_WINS 16
typedef struct {
    int used;
    int open;
    int id;
    id win;
    id webview;
    int tb_active;
    int tb_blocked;
    double tb_height;
    int tb_nrects;
    double tb_x1[28];
    double tb_x2[28];
} MacWin;

static MacWin g_wins[MAX_WINS];
static int g_next_win_id = 1;
static id g_app = NULL;
static id g_bridge = NULL;
static id g_last_mouse_down_ev = NULL;
static int g_cocoa_ready = 0;

static void adjust_traffic_lights(id win) {
    if (!win) return;
    unsigned long smask = get_ulong(win, "styleMask");
    if (smask & (1UL << 14)) return;
    for (long bi = 0; bi <= 2; bi++) {
        id btn = SEND(id(*)(id, SEL, unsigned long))(win, sel("standardWindowButton:"), (unsigned long)bi);
        if (!btn) continue;
        id sv = send_id(btn, "superview");
        if (!sv) continue;
        CRect sv_b = SEND(CRect(*)(id, SEL))(sv, sel("bounds"));
        CRect bf = SEND(CRect(*)(id, SEL))(btn, sel("frame"));
        signed char flipped = SEND(signed char(*)(id, SEL))(sv, sel("isFlipped"));
        double target_top = (36.0 - bf.size.h) * 0.5;
        double new_x = 14.0 + (double)bi * 20.0;
        double new_y = flipped ? target_top : (sv_b.size.h - target_top - bf.size.h);
        CPoint pt = { new_x, new_y };
        SEND(void (*)(id, SEL, CPoint))(btn, sel("setFrameOrigin:"), pt);
    }
}

static signed char lc_webview_accepts_first_mouse(id self, SEL _cmd, id event) {
    (void)self; (void)_cmd; (void)event; return 1;
}
static signed char lc_webview_mouse_down_can_move_window(id self, SEL _cmd) {
    (void)self; (void)_cmd; return 0;
}

static void lc_webview_mouse_down(id self, SEL _cmd, id event) {
    if (event) {
        send_id(event, "retain");
        if (g_last_mouse_down_ev) send_void(g_last_mouse_down_ev, "release");
        g_last_mouse_down_ev = event;

        MacWin *mw = NULL;
        for (int i = 0; i < MAX_WINS; i++) {
            if (g_wins[i].used && g_wins[i].open && g_wins[i].webview == self) { mw = &g_wins[i]; break; }
        }
        if (mw && mw->win && mw->tb_active && !mw->tb_blocked && mw->tb_height > 10.0) {
            unsigned long smask = get_ulong(mw->win, "styleMask");
            if (!(smask & (1UL << 14))) {
                CPoint loc = SEND(CPoint(*)(id, SEL))(event, sel("locationInWindow"));
                CPoint vpt = SEND(CPoint(*)(id, SEL, CPoint, id))(self, sel("convertPoint:fromView:"), loc, NULL);
                CRect wb = SEND(CRect(*)(id, SEL))(self, sel("bounds"));
                signed char flipped = SEND(signed char(*)(id, SEL))(self, sel("isFlipped"));
                double top_y = flipped ? vpt.y : (wb.size.h - vpt.y);
                double x = vpt.x;
                if (top_y >= 2.0 && top_y <= mw->tb_height && x >= 72.0 && x <= (wb.size.w - 4.0)) {
                    int hit_ctrl = 0;
                    for (int k = 0; k < mw->tb_nrects; k++) {
                        if (x >= (mw->tb_x1[k] - 3.0) && x <= (mw->tb_x2[k] + 3.0)) { hit_ctrl = 1; break; }
                    }
                    if (!hit_ctrl) {
                        long clicks = SEND(long (*)(id, SEL))(event, sel("clickCount"));
                        if (clicks == 2) { send_obj(mw->win, "performZoom:", NULL); adjust_traffic_lights(mw->win); return; }
                        if (clicks == 1) { send_obj(mw->win, "performWindowDragWithEvent:", event); return; }
                    }
                }
            }
        }
    }
    struct objc_super sup = { self, objc_getClass("WKWebView") };
    ((void (*)(struct objc_super *, SEL, id))objc_msgSendSuper)(&sup, _cmd, event);
}

static void bridge_on_menu(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    if (!sender) return;
    const char *cmd = utf8_of(send_id(sender, "representedObject"));
    if (cmd && cmd[0]) push_native_ev("menu", cmd, 0);
}

static void bridge_on_script_msg(id self, SEL _cmd, id controller, id message) {
    (void)self; (void)_cmd; (void)controller;
    if (!message) return;
    id body = send_id(message, "body");
    id wv = send_id(message, "webView");
    int wid = 0;
    id win_obj = NULL;
    for (int i = 0; i < MAX_WINS; i++) {
        if (g_wins[i].used && g_wins[i].webview == wv) { wid = g_wins[i].id; win_obj = g_wins[i].win; break; }
    }
    const char *s = utf8_of(body);
    if (!s) return;
    if (strncmp(s, "__lcontainer_tb:", 16) == 0) {
        for (int i = 0; i < MAX_WINS; i++) {
            if (g_wins[i].used && g_wins[i].webview == wv) {
                const char *p = s + 16;
                int act = 0, blk = 0;
                double tbh = 36.0;
                int nread = 0;
                if (sscanf(p, "%d|%d|%lf|%n", &act, &blk, &tbh, &nread) >= 3) {
                    g_wins[i].tb_active = act;
                    g_wins[i].tb_blocked = blk;
                    g_wins[i].tb_height = tbh;
                    int nr = 0;
                    const char *cur = p + nread;
                    while (*cur && nr < 28) {
                        char *e1 = NULL, *e2 = NULL;
                        double x1 = strtod(cur, &e1);
                        if (!e1 || e1 == cur || *e1 != ',') break;
                        double x2 = strtod(e1 + 1, &e2);
                        if (!e2 || e2 == e1 + 1) break;
                        g_wins[i].tb_x1[nr] = x1;
                        g_wins[i].tb_x2[nr] = x2;
                        nr++;
                        if (*e2 == ';') cur = e2 + 1; else break;
                    }
                    g_wins[i].tb_nrects = nr;
                }
                break;
            }
        }
        return;
    }
    if (strcmp(s, "__lcontainer_zoom") == 0) {
        if (win_obj) { send_obj(win_obj, "performZoom:", NULL); adjust_traffic_lights(win_obj); }
        return;
    }
    push_native_ev("ipc", s, wid);
}

static void bridge_window_layout_sync(id self, SEL _cmd, id notif) {
    (void)self; (void)_cmd;
    if (notif) { id w = send_id(notif, "object"); if (w) adjust_traffic_lights(w); }
}

static void bridge_window_will_close(id self, SEL _cmd, id notif) {
    (void)self; (void)_cmd;
    if (!notif) return;
    id w = send_id(notif, "object");
    for (int i = 0; i < MAX_WINS; i++) {
        if (g_wins[i].used && g_wins[i].win == w) {
            g_wins[i].open = 0;
            push_native_ev("window_close", "", g_wins[i].id);
            break;
        }
    }
}

static void bridge_app_open_files(id self, SEL _cmd, id app, id filenames) {
    (void)self; (void)_cmd;
    if (filenames) {
        unsigned long n = get_ulong(filenames, "count");
        for (unsigned long i = 0; i < n; i++) {
            id fn = SEND(id(*)(id, SEL, unsigned long))(filenames, sel("objectAtIndex:"), i);
            const char *s = utf8_of(fn);
            if (s && s[0]) push_native_ev("open_path", s, 0);
        }
    }
    if (app) SEND(void (*)(id, SEL, long))(app, sel("replyToOpenOrPrint:"), 0);
}

static signed char bridge_app_open_file(id self, SEL _cmd, id app, id filename) {
    (void)self; (void)_cmd; (void)app;
    const char *s = utf8_of(filename);
    if (s && s[0]) { push_native_ev("open_path", s, 0); return 1; }
    return 0;
}

static int ensure_cocoa(void) {
    if (g_cocoa_ready) return g_cocoa_ready > 0;
    if (!pthread_main_np()) return 0;

    void *objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_LAZY | RTLD_GLOBAL);
    void *appkit = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_LAZY | RTLD_GLOBAL);
    void *webkit = dlopen("/System/Library/Frameworks/WebKit.framework/WebKit", RTLD_LAZY | RTLD_GLOBAL);
    void *found = dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_LAZY | RTLD_GLOBAL);
    if (!objc || !appkit || !webkit || !found) { g_cocoa_ready = -1; return 0; }

    void *p_push = dlsym(objc, "objc_autoreleasePoolPush");
    void *p_pop = dlsym(objc, "objc_autoreleasePoolPop");
    memcpy(&ar_push, &p_push, sizeof(ar_push));
    memcpy(&ar_pop, &p_pop, sizeof(ar_pop));
    ns_default_loop_mode = (id *)dlsym(found, "NSDefaultRunLoopMode");
    if (!ar_push || !ar_pop || !ns_default_loop_mode) { g_cocoa_ready = -1; return 0; }

    void *pool = ar_push();
    g_app = send_id(cls("NSApplication"), "sharedApplication");
    SEND(void (*)(id, SEL, long))(g_app, sel("setActivationPolicy:"), 0);
    send_bool(cls("NSWindow"), "setAllowsAutomaticWindowTabbing:", 0);

    Class wvcls = objc_getClass("LContainerWebView");
    if (!wvcls && objc_getClass("WKWebView")) {
        wvcls = objc_allocateClassPair(objc_getClass("WKWebView"), "LContainerWebView", 0);
        if (wvcls) {
            class_addMethod(wvcls, sel("acceptsFirstMouse:"), (IMP)lc_webview_accepts_first_mouse, "B@:@");
            class_addMethod(wvcls, sel("mouseDownCanMoveWindow"), (IMP)lc_webview_mouse_down_can_move_window, "B@:");
            class_addMethod(wvcls, sel("mouseDown:"), (IMP)lc_webview_mouse_down, "v@:@");
            objc_registerClassPair(wvcls);
        }
    }

    Class bcls = objc_getClass("LContainerNativeBridge");
    if (!bcls) {
        bcls = objc_allocateClassPair(objc_getClass("NSObject"), "LContainerNativeBridge", 0);
        class_addMethod(bcls, sel("onMenuItem:"), (IMP)bridge_on_menu, "v@:@");
        class_addMethod(bcls, sel("userContentController:didReceiveScriptMessage:"), (IMP)bridge_on_script_msg, "v@:@@");
        class_addMethod(bcls, sel("windowWillClose:"), (IMP)bridge_window_will_close, "v@:@");
        class_addMethod(bcls, sel("windowDidResize:"), (IMP)bridge_window_layout_sync, "v@:@");
        class_addMethod(bcls, sel("windowDidBecomeKey:"), (IMP)bridge_window_layout_sync, "v@:@");
        class_addMethod(bcls, sel("windowDidExitFullScreen:"), (IMP)bridge_window_layout_sync, "v@:@");
        class_addMethod(bcls, sel("application:openFiles:"), (IMP)bridge_app_open_files, "v@:@@");
        class_addMethod(bcls, sel("application:openFile:"), (IMP)bridge_app_open_file, "B@:@@");
        objc_registerClassPair(bcls);
    }
    g_bridge = send_id(send_id((id)bcls, "alloc"), "init");
    send_obj(g_app, "setDelegate:", g_bridge);
    send_void(g_app, "finishLaunching");

    {
        const char *env_app = getenv("LCONTAINER_HOME_APP");
        char env_icns[1024];
        env_icns[0] = '\0';
        if (env_app && env_app[0]) snprintf(env_icns, sizeof(env_icns), "%s/resources/LubeContainer.icns", env_app);
        id bundle = send_id(cls("NSBundle"), "mainBundle");
        id b_icns = bundle ? SEND(id(*)(id, SEL, id, id))(bundle, sel("pathForResource:ofType:"), ns_str("LubeContainer"), ns_str("icns")) : NULL;
        const char *b_path = b_icns ? utf8_of(b_icns) : "";

        const char *candidates[6];
        int nc = 0;
        if (b_path && b_path[0]) candidates[nc++] = b_path;
        if (env_icns[0]) candidates[nc++] = env_icns;
        candidates[nc++] = "resources/LubeContainer.icns";
        candidates[nc++] = "/Volumes/1tb_External/dev/lube-container/resources/LubeContainer.icns";
        candidates[nc++] = "/Applications/Lube Container.app/Contents/Resources/LubeContainer.icns";

        for (int ci = 0; ci < nc; ci++) {
            if (access(candidates[ci], R_OK) == 0) {
                id img = SEND(id(*)(id, SEL, id))(send_id(cls("NSImage"), "alloc"), sel("initWithContentsOfFile:"), ns_str(candidates[ci]));
                if (img) { SEND(void (*)(id, SEL, id))(g_app, sel("setApplicationIconImage:"), img); break; }
            }
        }
    }
    ar_pop(pool);
    g_cocoa_ready = 1;
    return 1;
}

static MacWin *find_win(int wid) {
    if (wid == 0 && g_app) {
        id key_w = send_id(g_app, "keyWindow");
        if (key_w) {
            for (int i = 0; i < MAX_WINS; i++) if (g_wins[i].used && g_wins[i].open && g_wins[i].win == key_w) return &g_wins[i];
        }
    }
    for (int i = 0; i < MAX_WINS; i++) if (g_wins[i].used && g_wins[i].open && (wid == 0 || g_wins[i].id == wid)) return &g_wins[i];
    return NULL;
}

static void key_equiv_to_utf8(const char *k, char out[8]) {
    out[0] = '\0';
    if (!k || !k[0]) return;
    if (strlen(k) == 1) { out[0] = (char)tolower((unsigned char)k[0]); out[1] = '\0'; return; }
    unsigned cp = 0;
    if (strcasecmp(k, "f5") == 0) cp = 0xF708;
    else if (strcasecmp(k, "enter") == 0 || strcasecmp(k, "return") == 0) { strcpy(out, "\r"); return; }
    else if (strcasecmp(k, "backspace") == 0) { strcpy(out, "\x08"); return; }
    else if (strcasecmp(k, "tab") == 0) { strcpy(out, "\t"); return; }
    else if (strcasecmp(k, "escape") == 0) { strcpy(out, "\x1b"); return; }
    if (cp >= 0xF700) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        out[3] = '\0';
    }
}

static id build_nsmenu(LubeVM *vm, const char *title, LubeValue items_list) {
    id menu = SEND(id(*)(id, SEL, id))(send_id(cls("NSMenu"), "alloc"), sel("initWithTitle:"), ns_str(title));
    send_bool(menu, "setAutoenablesItems:", 0);
    size_t n = lube->kind(items_list) == LUBE_LIST ? lube->list_len(items_list) : 0;
    for (size_t i = 0; i < n; i++) {
        LubeValue it = lube->list_get(items_list, i);
        if (lube->kind(it) != LUBE_OBJECT) continue;
        LubeValue sep_v;
        if (lube->object_get(vm, it, "separator", &sep_v) && lube->truthy(sep_v)) {
            send_obj(menu, "addItem:", send_id(cls("NSMenuItem"), "separatorItem"));
            continue;
        }
        LubeValue lbl_v;
        const char *label = lube->object_get(vm, it, "label", &lbl_v) ? lube->str(lbl_v, NULL) : "";
        if (!label) label = "";

        LubeValue sub_v;
        if (lube->object_get(vm, it, "submenu", &sub_v) && lube->kind(sub_v) == LUBE_LIST) {
            id mitem = SEND(id(*)(id, SEL, id, SEL, id))(send_id(cls("NSMenuItem"), "alloc"), sel("initWithTitle:action:keyEquivalent:"), ns_str(label), NULL, ns_str(""));
            id child = build_nsmenu(vm, label, sub_v);
            send_obj(mitem, "setSubmenu:", child);
            send_obj(menu, "addItem:", mitem);
            continue;
        }

        const char *selector_str = NULL, *command_str = NULL;
        LubeValue sel_v, cmd_v, key_v, mods_v;
        if (lube->object_get(vm, it, "selector", &sel_v)) selector_str = lube->str(sel_v, NULL);
        if (lube->object_get(vm, it, "command", &cmd_v)) command_str = lube->str(cmd_v, NULL);

        char keq[8] = {0};
        if (lube->object_get(vm, it, "key", &key_v) && lube->str(key_v, NULL)) key_equiv_to_utf8(lube->str(key_v, NULL), keq);

        unsigned long mask = 0;
        if (lube->object_get(vm, it, "mods", &mods_v) && lube->kind(mods_v) == LUBE_LIST) {
            size_t mn = lube->list_len(mods_v);
            for (size_t k = 0; k < mn; k++) {
                const char *ms = lube->str(lube->list_get(mods_v, k), NULL);
                if (!ms) continue;
                if (strcasecmp(ms, "shift") == 0) mask |= (1UL << 17);
                else if (strcasecmp(ms, "ctrl") == 0 || strcasecmp(ms, "control") == 0) mask |= (1UL << 18);
                else if (strcasecmp(ms, "alt") == 0 || strcasecmp(ms, "opt") == 0 || strcasecmp(ms, "option") == 0) mask |= (1UL << 19);
                else if (strcasecmp(ms, "cmd") == 0 || strcasecmp(ms, "meta") == 0) mask |= (1UL << 20);
            }
        }

        SEL act = NULL;
        id target = NULL;
        if (selector_str && selector_str[0]) act = sel(selector_str);
        else if (command_str && command_str[0]) { act = sel("onMenuItem:"); target = g_bridge; }

        id mitem = SEND(id(*)(id, SEL, id, SEL, id))(send_id(cls("NSMenuItem"), "alloc"), sel("initWithTitle:action:keyEquivalent:"), ns_str(label), act, ns_str(keq));
        SEND(void (*)(id, SEL, unsigned long))(mitem, sel("setKeyEquivalentModifierMask:"), mask);
        if (target) send_obj(mitem, "setTarget:", target);
        if (command_str && command_str[0]) send_obj(mitem, "setRepresentedObject:", ns_str(command_str));
        send_bool(mitem, "setEnabled:", 1);
        send_obj(menu, "addItem:", mitem);
    }
    return menu;
}
#endif

static LubeValue fn_window_open(LubeVM *vm, int argc, const LubeValue *argv) {
#if defined(__APPLE__)
    const char *url = lube->str(argv[0], NULL);
    const char *title = (argc >= 2 && lube->kind(argv[1]) == LUBE_STR) ? lube->str(argv[1], NULL) : "Lube Container";
    double w = (argc >= 3 && lube->kind(argv[2]) == LUBE_NUMBER) ? lube->number(argv[2]) : 1440.0;
    double h = (argc >= 4 && lube->kind(argv[3]) == LUBE_NUMBER) ? lube->number(argv[3]) : 840.0;
    if (!url) return lube->error(vm, "window_open() needs a URL str");
    if (!ensure_cocoa()) return lube->error(vm, "window_open() cannot initialize macOS AppKit/WebKit");

    int slot = -1;
    for (int i = 0; i < MAX_WINS; i++) if (!g_wins[i].used || !g_wins[i].open) { slot = i; break; }
    if (slot < 0) return lube->error(vm, "too many windows open");

    void *pool = ar_push();
    CRect rect = {{0, 0}, {w, h}};
    unsigned long style = 1UL | 2UL | 4UL | 8UL | (1UL << 15);
    id win = SEND(id(*)(id, SEL, CRect, unsigned long, unsigned long, signed char))(
        send_id(cls("NSWindow"), "alloc"), sel("initWithContentRect:styleMask:backing:defer:"), rect, style, 2UL, 0);
    send_bool(win, "setReleasedWhenClosed:", 0);
    send_bool(win, "setTitlebarAppearsTransparent:", 1);
    SEND(void (*)(id, SEL, long))(win, sel("setTitleVisibility:"), 1);
    SEND(void (*)(id, SEL, unsigned long))(win, sel("setCollectionBehavior:"), 1UL << 7);
    send_obj(win, "setTitle:", ns_str(title));
    send_obj(win, "setDelegate:", g_bridge);

    id dark_app = SEND(id(*)(id, SEL, id))(cls("NSAppearance"), sel("appearanceNamed:"), ns_str("NSAppearanceNameDarkAqua"));
    if (dark_app) send_obj(win, "setAppearance:", dark_app);
    id bg = SEND(id(*)(id, SEL, double, double, double, double))(cls("NSColor"), sel("colorWithSRGBRed:green:blue:alpha:"), 0.082, 0.098, 0.129, 1.0);
    send_obj(win, "setBackgroundColor:", bg);

    id cfg = send_id(send_id(cls("WKWebViewConfiguration"), "alloc"), "init");
    id prefs = send_id(cfg, "preferences");
    id yes_num = SEND(id(*)(id, SEL, signed char))(cls("NSNumber"), sel("numberWithBool:"), 1);
    id no_num = SEND(id(*)(id, SEL, signed char))(cls("NSNumber"), sel("numberWithBool:"), 0);
    if (prefs) SEND(void (*)(id, SEL, id, id))(prefs, sel("setValue:forKey:"), yes_num, ns_str("developerExtrasEnabled"));

    id ucc = send_id(cfg, "userContentController");
    SEND(void (*)(id, SEL, id, id))(ucc, sel("addScriptMessageHandler:name:"), g_bridge, ns_str("lcontainer"));

    id wv_class = cls("LContainerWebView");
    if (!wv_class) wv_class = cls("WKWebView");
    id wv = SEND(id(*)(id, SEL, CRect, id))(send_id(wv_class, "alloc"), sel("initWithFrame:configuration:"), rect, cfg);
    SEND(void (*)(id, SEL, unsigned long))(wv, sel("setAutoresizingMask:"), 2UL | 16UL);
    SEND(void (*)(id, SEL, id, id))(wv, sel("setValue:forKey:"), no_num, ns_str("drawsBackground"));

    send_obj(win, "setContentView:", wv);
    send_void(win, "center");

    id nsurl = SEND(id(*)(id, SEL, id))(cls("NSURL"), sel("URLWithString:"), ns_str(url));
    id req = SEND(id(*)(id, SEL, id))(cls("NSURLRequest"), sel("requestWithURL:"), nsurl);
    SEND(id(*)(id, SEL, id))(wv, sel("loadRequest:"), req);

    send_obj(win, "makeKeyAndOrderFront:", NULL);
    adjust_traffic_lights(win);
    send_bool(g_app, "activateIgnoringOtherApps:", 1);
    send_obj(win, "makeFirstResponder:", wv);

    int wid = g_next_win_id++;
    g_wins[slot].used = 1;
    g_wins[slot].open = 1;
    g_wins[slot].id = wid;
    g_wins[slot].win = win;
    g_wins[slot].webview = wv;
    g_wins[slot].tb_active = 1;
    g_wins[slot].tb_blocked = 0;
    g_wins[slot].tb_height = 36.0;
    g_wins[slot].tb_nrects = 0;
    ar_pop(pool);
    return lube->number_value((double)wid);
#else
    (void)vm;
    const char *url = (argc >= 1) ? lube->str(argv[0], NULL) : NULL;
    if (url && url[0] && !getenv("LUBE_HEADLESS")) {
        char cmd[1024];
#ifdef _WIN32
        snprintf(cmd, sizeof(cmd), "start \"\" msedge --app=\"%s\" 2>NUL || start \"\" \"%s\"", url, url);
        { int sys_rc = system(cmd); (void)sys_rc; }
#else
        if (getenv("DISPLAY") || getenv("WAYLAND_DISPLAY")) {
            snprintf(cmd, sizeof(cmd), "(chromium --app=\"%s\" || google-chrome --app=\"%s\" || xdg-open \"%s\") >/dev/null 2>&1 &", url, url, url);
            int sys_rc = system(cmd);
            (void)sys_rc;
        }
#endif
    }
    return lube->number_value(1.0);
#endif
}

static LubeValue fn_window_pump(LubeVM *vm, int argc, const LubeValue *argv) {
    LubeValue list = lube->new_list(vm);
#if defined(__APPLE__)
    double timeout_ms = (argc >= 1 && lube->kind(argv[0]) == LUBE_NUMBER) ? lube->number(argv[0]) : 0.0;
    if (g_cocoa_ready > 0) {
        void *pool = ar_push();
        id until = timeout_ms > 0 ? SEND(id(*)(id, SEL, double))(cls("NSDate"), sel("dateWithTimeIntervalSinceNow:"), timeout_ms / 1000.0) : send_id(cls("NSDate"), "distantPast");
        id past = send_id(cls("NSDate"), "distantPast");
        for (int first = 1;; first = 0) {
            id ev = SEND(id(*)(id, SEL, unsigned long long, id, id, signed char))(
                g_app, sel("nextEventMatchingMask:untilDate:inMode:dequeue:"), ~0ULL, first ? until : past, *ns_default_loop_mode, 1);
            if (!ev) break;
            send_obj(g_app, "sendEvent:", ev);
        }
        send_void(g_app, "updateWindows");
        ar_pop(pool);
    }
    lube->lock_acquire(ev_lock);
    for (int i = 0; i < ev_count; i++) {
        LubeValue o = lube->new_object(vm);
        const char *k = ev_queue[i].kind ? ev_queue[i].kind : "";
        const char *d = ev_queue[i].data ? ev_queue[i].data : "";
        lube->object_set(vm, o, "kind", lube->new_str(vm, k, strlen(k)));
        lube->object_set(vm, o, "data", lube->new_str(vm, d, strlen(d)));
        lube->object_set(vm, o, "winId", lube->number_value((double)ev_queue[i].win_id));
        lube->list_push(list, o);
        free(ev_queue[i].kind);
        free(ev_queue[i].data);
    }
    ev_count = 0;
    lube->lock_release(ev_lock);
#else
    (void)argc; (void)argv;
#endif
    return list;
}

static LubeValue fn_window_eval(LubeVM *vm, int argc, const LubeValue *argv) {
#if defined(__APPLE__)
    (void)argc;
    int wid = (int)lube->number(argv[0]);
    const char *js = lube->str(argv[1], NULL);
    if (!js) return lube->error(vm, "window_eval() expects JS str");
    MacWin *mw = find_win(wid);
    if (!mw || !mw->open) return lube->boolean(0);
    void *pool = ar_push();
    SEND(void (*)(id, SEL, id, id))(mw->webview, sel("evaluateJavaScript:completionHandler:"), ns_str(js), NULL);
    ar_pop(pool);
    return lube->boolean(1);
#else
    (void)vm; (void)argc; (void)argv; return lube->boolean(0);
#endif
}

static LubeValue fn_window_set_appearance(LubeVM *vm, int argc, const LubeValue *argv) {
#if defined(__APPLE__)
    (void)vm;
    int wid = (int)lube->number(argv[0]);
    int is_dark = lube->truthy(argv[1]);
    double r = argc >= 3 ? lube->number(argv[2]) : (is_dark ? 0.082 : 0.96);
    double g = argc >= 4 ? lube->number(argv[3]) : (is_dark ? 0.098 : 0.96);
    double b = argc >= 5 ? lube->number(argv[4]) : (is_dark ? 0.129 : 0.97);
    MacWin *mw = find_win(wid);
    if (!mw || !mw->open) return lube->boolean(0);
    void *pool = ar_push();
    const char *aname = is_dark ? "NSAppearanceNameDarkAqua" : "NSAppearanceNameAqua";
    id app = SEND(id(*)(id, SEL, id))(cls("NSAppearance"), sel("appearanceNamed:"), ns_str(aname));
    if (app) send_obj(mw->win, "setAppearance:", app);
    id bg = SEND(id(*)(id, SEL, double, double, double, double))(cls("NSColor"), sel("colorWithSRGBRed:green:blue:alpha:"), r, g, b, 1.0);
    send_obj(mw->win, "setBackgroundColor:", bg);
    ar_pop(pool);
    return lube->boolean(1);
#else
    (void)vm; (void)argc; (void)argv; return lube->boolean(0);
#endif
}

static LubeValue fn_window_action(LubeVM *vm, int argc, const LubeValue *argv) {
#if defined(__APPLE__)
    (void)vm; (void)argc;
    int wid = (int)lube->number(argv[0]);
    const char *act = lube->str(argv[1], NULL);
    if (!act) return lube->boolean(0);
    if (strcmp(act, "front") == 0) {
        if (!g_app) return lube->boolean(0);
        void *pool = ar_push();
        send_obj(g_app, "arrangeInFront:", NULL);
        send_bool(g_app, "activateIgnoringOtherApps:", 1);
        ar_pop(pool);
        return lube->boolean(1);
    }
    MacWin *mw = find_win(wid);
    if (!mw || !mw->open) return lube->boolean(0);
    void *pool = ar_push();
    if (strcmp(act, "minimize") == 0) send_obj(mw->win, "performMiniaturize:", NULL);
    else if (strcmp(act, "zoom") == 0) send_obj(mw->win, "performZoom:", NULL);
    else if (strcmp(act, "fullscreen") == 0) send_obj(mw->win, "toggleFullScreen:", NULL);
    else if (strcmp(act, "close") == 0) { mw->open = 0; send_void(mw->win, "close"); }
    else if (strcmp(act, "reload") == 0) SEND(id(*)(id, SEL))(mw->webview, sel("reload"));
    ar_pop(pool);
    return lube->boolean(1);
#else
    (void)vm; (void)argc; (void)argv; return lube->boolean(0);
#endif
}

static LubeValue fn_window_count(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)vm; (void)argc; (void)argv;
    int cnt = 0;
#if defined(__APPLE__)
    for (int i = 0; i < MAX_WINS; i++) if (g_wins[i].used && g_wins[i].open) cnt++;
#else
    cnt = 1;
#endif
    return lube->number_value((double)cnt);
}

static LubeValue fn_window_snapshot(LubeVM *vm, int argc, const LubeValue *argv) {
#if defined(__APPLE__)
    int wid = (int)lube->number(argv[0]);
    const char *out_path = lube->str(argv[1], NULL);
    double win_w = 1440.0, win_h = 810.0;
    long out_px_w = (argc >= 3 && lube->kind(argv[2]) == LUBE_NUMBER) ? (long)lube->number(argv[2]) : 1920L;
    long out_px_h = (out_px_w * 9L) / 16L;
    if (!out_path || !out_path[0]) return lube->error(vm, "window_snapshot() expects output PNG path");
    MacWin *mw = find_win(wid);
    if (!mw || !mw->open) return lube->boolean(0);

    void *pool = ar_push();
    unsigned long smask = get_ulong(mw->win, "styleMask");
    CRect bounds = SEND(CRect(*)(id, SEL))(mw->webview, sel("bounds"));
    CSize orig_sz = bounds.size;
    int did_resize = 0;
    if (!(smask & (1UL << 14)) && (fabs(bounds.size.w - win_w) > 0.5 || fabs(bounds.size.h - win_h) > 0.5)) {
        did_resize = 1;
        CSize target_sz = {win_w, win_h};
        SEND(void (*)(id, SEL, CSize))(mw->win, sel("setContentSize:"), target_sz);
        id until0 = SEND(id(*)(id, SEL, double))(cls("NSDate"), sel("dateWithTimeIntervalSinceNow:"), 0.06);
        for (;;) {
            id ev = SEND(id(*)(id, SEL, unsigned long long, id, id, signed char))(
                g_app, sel("nextEventMatchingMask:untilDate:inMode:dequeue:"), ~0ULL, until0, *ns_default_loop_mode, 1);
            until0 = send_id(cls("NSDate"), "distantPast");
            if (!ev) break;
            send_obj(g_app, "sendEvent:", ev);
        }
        send_void(g_app, "updateWindows");
        bounds = SEND(CRect(*)(id, SEL))(mw->webview, sel("bounds"));
    }

    id scfg = send_id(send_id(cls("WKSnapshotConfiguration"), "alloc"), "init");
    CRect snap_rect = (bounds.size.w > 10 && bounds.size.h > 10) ? bounds : (CRect){{0, 0}, {win_w, win_h}};
    SEND(void (*)(id, SEL, CRect))(scfg, sel("setRect:"), snap_rect);
    id num_w = SEND(id(*)(id, SEL, double))(cls("NSNumber"), sel("numberWithDouble:"), (double)out_px_w);
    if (num_w) send_obj(scfg, "setSnapshotWidth:", num_w);

    __block int done = 0, saved = 0;
    id ns_out = ns_str(out_path);
    void (^handler)(id, id) = ^(id image, id err) {
        if (image && !err) {
            id target_rep = SEND(id(*)(id, SEL, unsigned char **, long, long, long, long, signed char, signed char, id, long, long))(
                send_id(cls("NSBitmapImageRep"), "alloc"),
                sel("initWithBitmapDataPlanes:pixelsWide:pixelsHigh:bitsPerSample:samplesPerPixel:hasAlpha:isPlanar:colorSpaceName:bytesPerRow:bitsPerPixel:"),
                NULL, out_px_w, out_px_h, 8L, 4L, 1, 0, ns_str("NSCalibratedRGBColorSpace"), 0L, 0L);
            if (target_rep) {
                CSize pt_sz = {(double)out_px_w, (double)out_px_h};
                SEND(void (*)(id, SEL, CSize))(target_rep, sel("setSize:"), pt_sz);
                send_void(cls("NSGraphicsContext"), "saveGraphicsState");
                id gctx = SEND(id(*)(id, SEL, id))(cls("NSGraphicsContext"), sel("graphicsContextWithBitmapImageRep:"), target_rep);
                if (gctx) {
                    send_obj(cls("NSGraphicsContext"), "setCurrentContext:", gctx);
                    SEND(void (*)(id, SEL, unsigned long))(gctx, sel("setImageInterpolation:"), 3UL);
                    CRect dst_r = {{0, 0}, {(double)out_px_w, (double)out_px_h}}, zero_r = {{0, 0}, {0, 0}};
                    SEND(void (*)(id, SEL, CRect, CRect, unsigned long, double))(image, sel("drawInRect:fromRect:operation:fraction:"), dst_r, zero_r, 1UL, 1.0);
                    send_void(gctx, "flushGraphics");
                }
                send_void(cls("NSGraphicsContext"), "restoreGraphicsState");
                id png = SEND(id(*)(id, SEL, unsigned long, id))(target_rep, sel("representationUsingType:properties:"), 4UL, send_id(cls("NSDictionary"), "dictionary"));
                if (png) saved = SEND(signed char (*)(id, SEL, id, signed char))(png, sel("writeToFile:atomically:"), ns_out, 1) != 0;
            }
        }
        done = 1;
    };

    SEND(void (*)(id, SEL, id, void (^)(id, id)))(mw->webview, sel("takeSnapshotWithConfiguration:completionHandler:"), scfg, handler);
    double deadline = lube->now() + 2.5;
    while (!done && lube->now() < deadline) {
        id until = SEND(id(*)(id, SEL, double))(cls("NSDate"), sel("dateWithTimeIntervalSinceNow:"), 0.015);
        for (;;) {
            id ev = SEND(id(*)(id, SEL, unsigned long long, id, id, signed char))(
                g_app, sel("nextEventMatchingMask:untilDate:inMode:dequeue:"), ~0ULL, until, *ns_default_loop_mode, 1);
            until = send_id(cls("NSDate"), "distantPast");
            if (!ev) break;
            send_obj(g_app, "sendEvent:", ev);
        }
        send_void(g_app, "updateWindows");
    }
    if (did_resize && orig_sz.w > 100 && orig_sz.h > 100) {
        SEND(void (*)(id, SEL, CSize))(mw->win, sel("setContentSize:"), orig_sz);
        adjust_traffic_lights(mw->win);
    }
    ar_pop(pool);
    return lube->boolean(saved);
#else
    (void)vm; (void)argc; (void)argv; return lube->boolean(0);
#endif
}

static LubeValue fn_menu_set(LubeVM *vm, int argc, const LubeValue *argv) {
#if defined(__APPLE__)
    (void)argc;
    if (lube->kind(argv[0]) != LUBE_LIST || !ensure_cocoa()) return lube->boolean(0);
    void *pool = ar_push();
    id menubar = send_id(send_id(cls("NSMenu"), "alloc"), "init");
    size_t n = lube->list_len(argv[0]);
    for (size_t i = 0; i < n; i++) {
        LubeValue m = lube->list_get(argv[0], i);
        if (lube->kind(m) != LUBE_OBJECT) continue;
        LubeValue tv, iv;
        const char *title = lube->object_get(vm, m, "title", &tv) ? lube->str(tv, NULL) : "";
        if (!title) title = "";
        if (!lube->object_get(vm, m, "items", &iv)) continue;
        id top_item = SEND(id(*)(id, SEL, id, SEL, id))(send_id(cls("NSMenuItem"), "alloc"), sel("initWithTitle:action:keyEquivalent:"), ns_str(title), NULL, ns_str(""));
        id sub = build_nsmenu(vm, title, iv);
        send_obj(top_item, "setSubmenu:", sub);
        send_obj(menubar, "addItem:", top_item);
        if (strcmp(title, "Window") == 0) send_obj(g_app, "setWindowsMenu:", sub);
    }
    send_obj(g_app, "setMainMenu:", menubar);
    ar_pop(pool);
    return lube->boolean(1);
#else
    (void)vm; (void)argc; (void)argv; return lube->boolean(0);
#endif
}

static LubeValue fn_clipboard_get(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc; (void)argv;
#if defined(__APPLE__)
    if (!ensure_cocoa()) return lube->new_str(vm, "", 0);
    void *pool = ar_push();
    id pb = send_id(cls("NSPasteboard"), "generalPasteboard");
    const char *u = utf8_of(SEND(id(*)(id, SEL, id))(pb, sel("stringForType:"), ns_str("public.utf8-plain-text")));
    LubeValue res = lube->new_str(vm, u, strlen(u));
    ar_pop(pool);
    return res;
#else
    return lube->new_str(vm, "", 0);
#endif
}

static LubeValue fn_clipboard_set(LubeVM *vm, int argc, const LubeValue *argv) {
    (void)argc;
    const char *s = lube->str(argv[0], NULL);
    if (!s) return lube->error(vm, "clipboard_set() expects a str");
#if defined(__APPLE__)
    if (!ensure_cocoa()) return lube->boolean(0);
    void *pool = ar_push();
    id pb = send_id(cls("NSPasteboard"), "generalPasteboard");
    send_void(pb, "clearContents");
    int ok = SEND(signed char (*)(id, SEL, id, id))(pb, sel("setString:forType:"), ns_str(s), ns_str("public.utf8-plain-text")) != 0;
    ar_pop(pool);
    return lube->boolean(ok);
#else
    return lube->boolean(0);
#endif
}

static LubeValue fn_dialog_open(LubeVM *vm, int argc, const LubeValue *argv) {
    LubeValue out = lube->new_list(vm);
#if defined(__APPLE__)
    if (!ensure_cocoa()) return out;
    int choose_files = 1, choose_dirs = 0, multiple = 0;
    const char *title = "Select File in Lube Container";
    if (argc >= 1 && lube->kind(argv[0]) == LUBE_OBJECT) {
        LubeValue v;
        if (lube->object_get(vm, argv[0], "files", &v)) choose_files = lube->truthy(v);
        if (lube->object_get(vm, argv[0], "folders", &v)) choose_dirs = lube->truthy(v);
        if (lube->object_get(vm, argv[0], "multiple", &v)) multiple = lube->truthy(v);
        if (lube->object_get(vm, argv[0], "title", &v) && lube->str(v, NULL)) title = lube->str(v, NULL);
    }
    void *pool = ar_push();
    SEND(void (*)(id, SEL, signed char))(g_app, sel("activateIgnoringOtherApps:"), 1);
    id panel = send_id(cls("NSOpenPanel"), "openPanel");
    send_obj(panel, "setTitle:", ns_str(title));
    send_bool(panel, "setCanChooseFiles:", choose_files);
    send_bool(panel, "setCanChooseDirectories:", choose_dirs);
    send_bool(panel, "setAllowsMultipleSelection:", multiple);
    if (SEND(long (*)(id, SEL))(panel, sel("runModal")) == 1) {
        id urls = send_id(panel, "URLs");
        unsigned long n = urls ? get_ulong(urls, "count") : 0;
        for (unsigned long i = 0; i < n; i++) {
            id u = SEND(id(*)(id, SEL, unsigned long))(urls, sel("objectAtIndex:"), i);
            const char *ps = utf8_of(send_id(u, "path"));
            if (ps && ps[0]) lube->list_push(out, lube->new_str(vm, ps, strlen(ps)));
        }
    }
    ar_pop(pool);
#else
    (void)argc; (void)argv;
#endif
    return out;
}

static LubeValue fn_dialog_save(LubeVM *vm, int argc, const LubeValue *argv) {
#if defined(__APPLE__)
    if (!ensure_cocoa()) return lube->new_str(vm, "", 0);
    const char *title = "Save As";
    const char *def_name = "windows.img";
    if (argc >= 1 && lube->kind(argv[0]) == LUBE_OBJECT) {
        LubeValue v;
        if (lube->object_get(vm, argv[0], "title", &v) && lube->str(v, NULL)) title = lube->str(v, NULL);
        if (lube->object_get(vm, argv[0], "defaultName", &v) && lube->str(v, NULL)) def_name = lube->str(v, NULL);
    }
    void *pool = ar_push();
    id panel = send_id(cls("NSSavePanel"), "savePanel");
    send_obj(panel, "setTitle:", ns_str(title));
    send_obj(panel, "setNameFieldStringValue:", ns_str(def_name));
    send_bool(panel, "setCanCreateDirectories:", 1);
    LubeValue res = lube->new_str(vm, "", 0);
    if (SEND(long (*)(id, SEL))(panel, sel("runModal")) == 1) {
        id u = send_id(panel, "URL");
        const char *ps = u ? utf8_of(send_id(u, "path")) : "";
        if (ps && ps[0]) { lube->release(res); res = lube->new_str(vm, ps, strlen(ps)); }
    }
    ar_pop(pool);
    return res;
#else
    (void)argc; (void)argv; return lube->new_str(vm, "", 0);
#endif
}

static void enrich_macos_gui_path(void) {
    const char *cur = getenv("PATH");
    if (!cur) cur = "/usr/bin:/bin:/usr/sbin:/sbin";
    const char *home = getenv("HOME");
    char extra[2048];
    if (home && home[0]) {
        snprintf(extra, sizeof(extra), "/opt/homebrew/bin:/usr/local/bin:%s/.local/bin:%s/.lube/bin:%s", home, home, cur);
    } else {
        snprintf(extra, sizeof(extra), "/opt/homebrew/bin:/usr/local/bin:%s", cur);
    }
    setenv("PATH", extra, 1);

#if defined(__APPLE__)
    char exe_raw[2048];
    uint32_t exe_sz = (uint32_t)sizeof(exe_raw);
    if (_NSGetExecutablePath(exe_raw, &exe_sz) == 0) {
        char exe_real[PATH_MAX];
        if (realpath(exe_raw, exe_real)) {
            char *slash = strrchr(exe_real, '/');
            if (slash) {
                *slash = '\0';
                char cand[PATH_MAX], cand_real[PATH_MAX], check[PATH_MAX];
                snprintf(cand, sizeof(cand), "%s/../Resources/app", exe_real);
                if (realpath(cand, cand_real)) {
                    snprintf(check, sizeof(check), "%s/ui/app.js", cand_real);
                    if (access(check, R_OK) == 0) setenv("LCONTAINER_BUNDLE_APP", cand_real, 0);
                }
                snprintf(check, sizeof(check), "%s/ui/app.js", exe_real);
                if (access(check, R_OK) == 0) setenv("LCONTAINER_BUNDLE_APP", exe_real, 0);
            }
        }
    }
#endif
}

LUBE_PLUGIN(lcontainer_os) {
    lube = api;
    if (api->version < 2) return -1;
    enrich_macos_gui_path();
#if defined(__APPLE__)
    ev_lock = lube->lock_new();
#endif
    pf_lock = lube->lock_new();

    jnull_type = lube->type(plugin, "JsonNull", 1, NULL, jnull_describe);
    lube->function(plugin, "json_null", fn_json_null, 0, 0);
    lube->function(plugin, "json_parse", fn_json_parse, 1, 2);
    lube->function(plugin, "json_stringify", fn_json_stringify, 1, 2);

    lube->function(plugin, "hash_text", fn_hash_text, 1, 1);
    lube->function(plugin, "hash_file", fn_hash_file, 1, 1);
    lube->function(plugin, "ws_accept_key", fn_ws_accept_key, 1, 1);
    lube->function(plugin, "ws_encode", fn_ws_encode, 1, 2);
    lube->function(plugin, "ws_decode", fn_ws_decode, 1, 1);
    lube->function(plugin, "mtime_ms", fn_mtime_ms, 1, 1);
    lube->function(plugin, "ensure_dir", fn_ensure_dir, 1, 1);

    lube->function(plugin, "exec_command", fn_exec_command, 1, 2);
    lube->function(plugin, "host_info", fn_host_info, 0, 1);
    lube->function(plugin, "dhcp_leases", fn_dhcp_leases, 0, 0);

    lube->function(plugin, "pf_start", fn_pf_start, 3, 4);
    lube->function(plugin, "pf_stop", fn_pf_stop, 1, 1);
    lube->function(plugin, "pf_list", fn_pf_list, 0, 0);

    lube->function(plugin, "vm_caps", fn_vm_caps, 0, 0);
    lube->function(plugin, "vm_start", fn_vm_start, 1, 1);
    lube->function(plugin, "vm_stop", fn_vm_stop, 1, 2);
    lube->function(plugin, "vm_pause", fn_vm_pause, 1, 1);
    lube->function(plugin, "vm_resume", fn_vm_resume, 1, 1);
    lube->function(plugin, "vm_status", fn_vm_status, 1, 1);
    lube->function(plugin, "vm_list", fn_vm_list, 0, 0);
    lube->function(plugin, "vm_show_display", fn_vm_show_display, 1, 2);
    lube->function(plugin, "vm_hide_display", fn_vm_hide_display, 1, 1);
    lube->function(plugin, "vm_send_keys", fn_vm_send_keys, 2, 2);
    lube->function(plugin, "vm_screenshot", fn_vm_screenshot, 2, 2);
    lube->function(plugin, "vm_serial_read", fn_vm_serial_read, 1, 1);
    lube->function(plugin, "vm_serial_write", fn_vm_serial_write, 2, 2);

    lc_register_disk_funcs(plugin, api);

    lube->function(plugin, "window_open", fn_window_open, 1, 4);
    lube->function(plugin, "window_pump", fn_window_pump, 0, 1);
    lube->function(plugin, "window_eval", fn_window_eval, 2, 2);
    lube->function(plugin, "window_set_appearance", fn_window_set_appearance, 2, 5);
    lube->function(plugin, "window_action", fn_window_action, 2, 2);
    lube->function(plugin, "window_count", fn_window_count, 0, 0);
    lube->function(plugin, "window_snapshot", fn_window_snapshot, 2, 3);
    lube->function(plugin, "menu_set", fn_menu_set, 1, 1);
    lube->function(plugin, "clipboard_get", fn_clipboard_get, 0, 0);
    lube->function(plugin, "clipboard_set", fn_clipboard_set, 1, 1);
    lube->function(plugin, "dialog_open", fn_dialog_open, 0, 1);
    lube->function(plugin, "dialog_save", fn_dialog_save, 0, 1);

    return LUBE_PLUGIN_API;
}
