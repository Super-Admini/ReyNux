/*
 * ReyaiOS 运行库 — 程序入口（crt0）
 *
 * 内核 exec 装载 ELF 后，用 iretq 进 ring3，并把
 *     RDI = argv 数组首地址（指针数组，NULL 结尾，铺在新用户栈顶上）
 * 交给我们（见 kernel/thread.c:exec_build_argv）。所以入口签名是
 * `_start(char **argv)`，不是裸的 `_start(void)`。
 *
 * **不在这里打开 /dev/console**，这一点是刻意的：
 *   Unix 的模型是 init 打开控制台、之后所有人继承。fork 会复制文件表，
 *   exec 保留文件表，所以 shell 启动的程序天然就带着正确的 0/1/2 ——
 *   包括被重定向过的那些。如果这里无条件 open 三次，fd 分配取的是
 *   最小空洞，会把 shell 精心接好的管道/文件描述符直接顶掉，
 *   表现为"`ls > out` 写到了屏幕上"。
 *   只在 0/1/2 真的缺失时才兜底打开（用 lseek 探活），这样单独 exec
 *   一个程序也还能跑。
 */
#include "rey.h"

extern int main(int argc, char **argv);

static char *g_argv_store[REYNUX_EXEC_MAX_ARGV + 8];

void _start(char **argv)
{
    int argc = 0;
    if (argv) {
        while (argv[argc] && argc < REYNUX_EXEC_MAX_ARGV) {
            g_argv_store[argc] = argv[argc];
            argc++;
        }
    }
    g_argv_store[argc] = NULL;
    g_argv0 = argc ? g_argv_store[0] : "?";

    /* 兜底：只在描述符确实空着的时候才打开控制台 */
    for (int fd = 0; fd < 3; fd++)
        if (!sys_fd_valid(fd)) sys_open("/dev/console", O_RDWR);

    heap_init();
    os_identity_init();

    int rc = main(argc, g_argv_store);
    sys_exit(rc);
    for (;;) { }
}
