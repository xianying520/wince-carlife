/* ============================================================================
 * adb_crypto.c —— ADB 主机认证需要的三件最小工具（纯 C，无系统依赖）
 *
 *   ① SHA-1
 *   ② 2048 位模幂（Montgomery / CIOS，32 位 limb）
 *   ③ RSA PKCS#1 v1.5 签名（DigestInfo(SHA-1) 前缀固定）
 *
 * 为什么自己写：WinCE 6 上 CryptoAPI 不保证存在，OpenSSL 又太重（还要交叉编译）。
 * 认证只在插线那一刻做一次，慢一点（ARM11 上约 0.5~1 s）完全无所谓。
 *
 * 正确性用本机 tcc + openssl 验签来保证（见 test_adb_crypto.c）：
 * 签名结果拿去 `openssl dgst -sha1 -verify` 必须通过，不靠"看起来对"。
 * ==========================================================================*/
#include "adb_crypto.h"
#include <string.h>

/* ------------------------------- SHA-1 ---------------------------------- */
typedef struct {
    unsigned int  h[5];
    unsigned long long len;
    unsigned char buf[64];
    int n;
} sha1_ctx;

static unsigned int rol32(unsigned int v, int s) { return (v << s) | (v >> (32 - s)); }

static void sha1_block(sha1_ctx *c, const unsigned char *p)
{
    unsigned int w[80], a, b, d, e, f, k, t;
    int i;
    unsigned int cc = c->h[2];
    for (i = 0; i < 16; i++) {
        w[i] = ((unsigned int)p[i * 4] << 24) | ((unsigned int)p[i * 4 + 1] << 16)
             | ((unsigned int)p[i * 4 + 2] << 8) | (unsigned int)p[i * 4 + 3];
    }
    for (i = 16; i < 80; i++) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4];
    for (i = 0; i < 80; i++) {
        if (i < 20)      { f = (b & cc) | ((~b) & d);        k = 0x5A827999u; }
        else if (i < 40) { f = b ^ cc ^ d;                   k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDCu; }
        else             { f = b ^ cc ^ d;                   k = 0xCA62C1D6u; }
        t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = rol32(b, 30); b = a; a = t;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}

void adb_sha1_init(sha1_ctx *c)
{
    c->h[0] = 0x67452301u; c->h[1] = 0xEFCDAB89u; c->h[2] = 0x98BADCFEu;
    c->h[3] = 0x10325476u; c->h[4] = 0xC3D2E1F0u;
    c->len = 0; c->n = 0;
}

void adb_sha1_update(sha1_ctx *c, const void *data, unsigned int len)
{
    const unsigned char *p = (const unsigned char *)data;
    c->len += len;
    while (len--) {
        c->buf[c->n++] = *p++;
        if (c->n == 64) { sha1_block(c, c->buf); c->n = 0; }
    }
}

void adb_sha1_final(sha1_ctx *c, unsigned char out[20])
{
    unsigned long long bits = c->len * 8;
    unsigned char pad = 0x80;
    int i;
    adb_sha1_update(c, &pad, 1);
    pad = 0;
    while (c->n != 56) adb_sha1_update(c, &pad, 1);
    for (i = 7; i >= 0; i--) {
        unsigned char b = (unsigned char)((bits >> (i * 8)) & 0xFF);
        adb_sha1_update(c, &b, 1);
    }
    for (i = 0; i < 5; i++) {
        out[i * 4]     = (unsigned char)(c->h[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->h[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->h[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(c->h[i]);
    }
}

void adb_sha1(const void *data, unsigned int len, unsigned char out[20])
{
    sha1_ctx c;
    adb_sha1_init(&c);
    adb_sha1_update(&c, data, len);
    adb_sha1_final(&c, out);
}

/* ==========================================================================
 * 2048 位无符号整数：32 位 limb，小端（limb[0] = 最低 32 位）
 * ==========================================================================*/
#define NL 64

static void bn_zero(unsigned int *a) { int i; for (i = 0; i < NL; i++) a[i] = 0; }

static void bn_from_le(unsigned int *a, const unsigned char *b)
{
    int i;
    for (i = 0; i < NL; i++) {
        a[i] = (unsigned int)b[i * 4]
             | ((unsigned int)b[i * 4 + 1] << 8)
             | ((unsigned int)b[i * 4 + 2] << 16)
             | ((unsigned int)b[i * 4 + 3] << 24);
    }
}

static void bn_to_le(const unsigned int *a, unsigned char *b)
{
    int i;
    for (i = 0; i < NL; i++) {
        b[i * 4]     = (unsigned char)(a[i]);
        b[i * 4 + 1] = (unsigned char)(a[i] >> 8);
        b[i * 4 + 2] = (unsigned char)(a[i] >> 16);
        b[i * 4 + 3] = (unsigned char)(a[i] >> 24);
    }
}

/* Montgomery CIOS：r = a*b*R^-1 mod n（R = 2^2048） */
static void mont_mul(unsigned int *r, const unsigned int *a, const unsigned int *b,
                     const unsigned int *n, unsigned int n0inv)
{
    unsigned int t[NL + 2];
    int i, j;

    memset(t, 0, sizeof(t));
    for (i = 0; i < NL; i++) {
        unsigned long long c = 0;
        unsigned int m;

        for (j = 0; j < NL; j++) {
            c += (unsigned long long)t[j] + (unsigned long long)a[j] * (unsigned long long)b[i];
            t[j] = (unsigned int)c;
            c >>= 32;
        }
        c += t[NL];
        t[NL] = (unsigned int)c;
        t[NL + 1] = (unsigned int)(c >> 32);

        m = (unsigned int)(((unsigned long long)t[0] * (unsigned long long)n0inv) & 0xFFFFFFFFu);
        c = 0;
        for (j = 0; j < NL; j++) {
            c += (unsigned long long)t[j] + (unsigned long long)m * (unsigned long long)n[j];
            t[j] = (unsigned int)c;
            c >>= 32;
        }
        c += t[NL];
        t[NL] = (unsigned int)c;
        t[NL + 1] += (unsigned int)(c >> 32);

        for (j = 0; j < NL; j++) t[j] = t[j + 1];
        t[NL] = t[NL + 1];
        t[NL + 1] = 0;
    }

    /* 结果可能 >= n：减一次。
       ★ 必须把 t[NL]（第 65 个 limb）也算进比较/减法里 —— CIOS 结束时
       t 占 NL+1 个字，若 t[NL]==1 说明 t ≥ 2^2048 > n，只看低 64 个字会漏减。*/
    {
        int ge = (t[NL] != 0);
        if (!ge) {
            for (j = NL - 1; j >= 0; j--) {
                if (t[j] != n[j]) { ge = (t[j] > n[j]); break; }
            }
        }
        if (ge) {
            unsigned long long borrow = 0;
            for (j = 0; j < NL; j++) {
                unsigned long long v = (unsigned long long)t[j] - n[j] - borrow;
                t[j] = (unsigned int)v;
                borrow = (v >> 63) & 1u;
            }
            t[NL] -= (unsigned int)borrow;
        }
    }
    memcpy(r, t, sizeof(unsigned int) * NL);
}

/* r = base^e mod n（e 为 256 字节小端；用滑动窗口 4 位加速） */
static void bn_modexp(unsigned int *r, const unsigned int *base,
                      const unsigned char *e_le, int ebytes,
                      const unsigned int *n, unsigned int n0inv, const unsigned int *rr)
{
    unsigned int base_m[NL], acc[NL], one[NL], tbl[16][NL];
    int i, j, bit;

    /* 转 Montgomery 域：base_m = base*R mod n；acc = R mod n */
    mont_mul(base_m, base, rr, n, n0inv);
    bn_zero(one); one[0] = 1;
    mont_mul(acc, one, rr, n, n0inv);

    /* 预计算 tbl[i] = base_m^i */
    memcpy(tbl[0], acc, sizeof(acc));
    memcpy(tbl[1], base_m, sizeof(base_m));
    for (i = 2; i < 16; i++) mont_mul(tbl[i], tbl[i - 1], base_m, n, n0inv);

    /* 从最高位开始，4 位窗口 */
    for (i = ebytes - 1; i >= 0; i--) {
        unsigned int byte = e_le[i];
        /* 处理 8 位：每 4 位一个窗口 → 高 4 位先，低 4 位后 */
        for (bit = 0; bit < 2; bit++) {
            unsigned int nib = (bit == 0) ? (byte >> 4) : (byte & 0x0F);
            int k;
            /* 平方 4 次（第一次遇到前导 0 时可省，但这里不省，逻辑简单） */
            for (k = 0; k < 4; k++) mont_mul(acc, acc, acc, n, n0inv);
            if (nib) mont_mul(acc, acc, tbl[nib], n, n0inv);
        }
    }
    /* 出 Montgomery 域 */
    bn_zero(one); one[0] = 1;
    mont_mul(r, acc, one, n, n0inv);
}

/* ==========================================================================
 * RSA PKCS#1 v1.5（SHA-1）签名
 * ==========================================================================*/
static const unsigned char SHA1_DIGESTINFO[] = {
    0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2B, 0x0E, 0x03, 0x02, 0x1A,
    0x05, 0x00, 0x04, 0x14
};

int adb_rsa_sign_sha1(const unsigned char *msg, int msg_len, unsigned char out[256])
{
    unsigned char digest[20], em[256];
    unsigned int n[NL], d[NL], rr[NL], sig[NL];
    int i, ps_len;

    adb_sha1(msg, (unsigned int)msg_len, digest);

    /* EM = 00 01 FF…FF 00 || DigestInfo || H */
    ps_len = 256 - 3 - (int)sizeof(SHA1_DIGESTINFO) - 20;
    if (ps_len < 8) return -1;
    em[0] = 0x00; em[1] = 0x01;
    for (i = 0; i < ps_len; i++) em[2 + i] = 0xFF;
    em[2 + ps_len] = 0x00;
    memcpy(em + 3 + ps_len, SHA1_DIGESTINFO, sizeof(SHA1_DIGESTINFO));
    memcpy(em + 3 + ps_len + sizeof(SHA1_DIGESTINFO), digest, 20);

    bn_from_le(n, g_adb_n_le);
    bn_from_le(d, g_adb_d_le);
    bn_from_le(rr, g_adb_rr_le);

    {
        unsigned int m[NL];
        unsigned char em_le[256];
        for (i = 0; i < 256; i++) em_le[i] = em[255 - i];    /* 大端 EM → 小端输入 */
        bn_from_le(m, em_le);
        bn_modexp(sig, m, g_adb_d_le, 256, n, g_adb_n0inv, rr);
        /* ★ 签名是**大端**输出（与 EM 同序）：ADB 把它原样发给手机，
           小端会被当成 ≥ n 的数直接拒绝。*/
        {
            unsigned char tmp[256];
            bn_to_le(sig, tmp);
            for (i = 0; i < 256; i++) out[i] = tmp[255 - i];
        }
    }
    return 0;
}

/* ADB 公钥格式：len(4) n0inv(4) n(256) rr(256) e(4)，全部小端 */
void adb_pubkey(unsigned char out[524])
{
    unsigned char *p = out;
    int i;
    for (i = 0; i < 4; i++) p[i] = (unsigned char)((256u >> (8 * i)) & 0xFF);
    p += 4;
    for (i = 0; i < 4; i++) p[i] = (unsigned char)((g_adb_n0inv >> (8 * i)) & 0xFF);
    p += 4;
    memcpy(p, g_adb_n_le, 256); p += 256;
    memcpy(p, g_adb_rr_le, 256); p += 256;
    for (i = 0; i < 4; i++) p[i] = (unsigned char)((g_adb_e >> (8 * i)) & 0xFF);
}
