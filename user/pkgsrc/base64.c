/*
 * ReyaiOS 软件包 — base64
 *
 * 用法:
 *     base64 [文件]        编码（省略文件则读标准输入）
 *     base64 -d [文件]     解码
 *     base64 -w N [文件]   编码时每 N 字符换行（默认 76，0 = 不换行）
 *
 * 这是"专门为 ReyaiOS 写的软件"的一个样板：freestanding C，直接链接
 * ReyaiOS 运行库，编译成 ReyaiOS 的 ELF，由 pkg 装到 /bin/base64。
 * 它不依赖任何外部 libc —— 这台机器上没有 libc。
 *
 * 解码器是**严格**的：遇到非法字符就报错退出，而不是静默跳过。
 * 宽松解码（忽略空白、容忍缺 padding）看起来"更友好"，代价是
 * 一个被截断的文件会被解出半截数据、而且不报错 —— 那才是真的坑。
 */
#include "rey.h"

static const char B64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int encode(int fd, int wrap)
{
    u8 in[3];
    int col = 0;
    for (;;) {
        long n = fs_read(fd, in, 3);
        if (n < 0) return 1;
        if (n == 0) break;
        char out[4];
        out[0] = B64[in[0] >> 2];
        out[1] = B64[((in[0] & 0x03) << 4) | (n > 1 ? (in[1] >> 4) : 0)];
        out[2] = (n > 1) ? B64[((in[1] & 0x0F) << 2) | (n > 2 ? (in[2] >> 6) : 0)] : '=';
        out[3] = (n > 2) ? B64[in[2] & 0x3F] : '=';
        for (int i = 0; i < 4; i++) {
            out_char(STDOUT_FILENO, out[i]);
            if (wrap > 0 && ++col == wrap) { out_char(STDOUT_FILENO, '\n'); col = 0; }
        }
        if (n < 3) break;
    }
    if (col) out_char(STDOUT_FILENO, '\n');
    return 0;
}

static int decode(int fd)
{
    int quad[4];
    int qn = 0;
    int pad = 0;
    char buf[1024];
    int bad = 0;

    for (;;) {
        long n = fs_read(fd, buf, sizeof(buf));
        if (n < 0) return 1;
        if (n == 0) break;
        for (long i = 0; i < n; i++) {
            char c = buf[i];
            /* 解码时**允许**且只允许空白：其他任何字符都当成损坏 */
            if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
            if (c == '=') {
                quad[qn++] = 0;
                pad++;
            } else {
                int v = b64_val(c);
                if (v < 0) {
                    fprintf(STDERR_FILENO, "base64: invalid character '%c' (0x%02x)\n",
                            (c >= 32 && c < 127) ? c : '?', (unsigned)(u8)c);
                    bad = 1;
                    return 1;
                }
                quad[qn++] = v;
            }
            if (qn == 4) {
                u8 out[3];
                out[0] = (u8)((quad[0] << 2) | (quad[1] >> 4));
                out[1] = (u8)(((quad[1] & 0x0F) << 4) | (quad[2] >> 2));
                out[2] = (u8)(((quad[2] & 0x03) << 6) | quad[3]);
                int emit = 3 - pad;
                if (emit > 0) fs_write(STDOUT_FILENO, out, (usize)emit);
                qn = 0;
                pad = 0;
            }
        }
    }
    if (qn != 0) {
        fprintf(STDERR_FILENO, "base64: input is truncated (%d characters left, fewer than one group)\n", qn);
        return 1;
    }
    (void)bad;
    return 0;
}

int main(int argc, char **argv)
{
    int dec = 0, wrap = 76;
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") || !strcmp(argv[i], "--decode")) dec = 1;
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) wrap = atoi(argv[++i]);
        else if (!str_has_prefix(argv[i], "-w")) wrap = atoi(argv[i] + 2);
        else path = argv[i];
    }
    long fd = STDIN_FILENO;
    int opened = 0;
    if (path) {
        fd = fs_open(path, O_RDONLY);
        if (fd < 0) { fprintf(STDERR_FILENO, "base64: '%s': not found\n", path); return 1; }
        opened = 1;
    }
    int rc = dec ? decode((int)fd) : encode((int)fd, wrap);
    if (opened) fs_close((int)fd);
    return rc;
}
