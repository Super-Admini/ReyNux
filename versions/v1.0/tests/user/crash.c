/*
 * crash —— "用户态跑飞不许带走内核"的**验收程序**（只进测试构建）
 *
 * 要证明的事只有一件，但它必须被证据钉死：
 *
 *   用户进程执行了非法指令 / 访问了非法地址时，**死的是它自己**，
 *   内核照常运行，shell 回到提示符，`echo $?` 能拿到 128+signo。
 *
 * 为什么值得单独一个程序：修这条之前，用户态任何一个 #UD/#GP/#PF 都会
 * 走进 isr_dispatch 的 `panic()` —— 屏幕一屏 dump、机器停住，而"用户程序
 * 写错了"和"内核有 bug"这两件性质完全不同的事，表现形式一模一样。
 *
 * 两种模式（argv[1]）：
 *   pf  → 往地址 0 写一个字节（NULL 解引用）→ 期望 #PF → SIGSEGV → 退出码 139
 *   ud  → 执行 ud2                            → 期望 #UD → SIGILL  → 退出码 132
 *
 * 输出是**无缓冲直写**的（fmt.c 的 printf 直接 out_n），所以进程被杀掉
 * 之前打的每一行都一定在串口里 —— 这是本测试唯一可靠的"我确实跑到了这里"。
 */
#include "rey.h"

/* 把 0 号地址解引用做实：加 volatile 防止编译器看出这是 UB 直接优化掉，
 * 加 -O2 下也不会被杀 —— 实测过不加 volatile 整个函数会被折成一条 ud2。 */
static void trigger_pf(void)
{
    printf("crash: 即将写入地址 0（NULL 解引用，期望 #PF → SIGSEGV）\n");
    *(volatile unsigned char *)0 = 0x5A;
    printf("crash: BUG —— 写入地址 0 竟然成功了，本行不该出现\n");
}

static void trigger_ud(void)
{
    printf("crash: 即将执行 ud2（期望 #UD → SIGILL）\n");
    __asm__ volatile("ud2");
    printf("crash: BUG —— ud2 之后竟然还能执行，本行不该出现\n");
}

int main(int argc, char **argv)
{
    const char *mode = (argc > 1) ? argv[1] : "pf";

    printf("crash: pid=%ld mode=%s\n", sys_getpid(), mode);

    if (mode[0] == 'u' && mode[1] == 'd') trigger_ud();
    else                                   trigger_pf();

    /* 走到这里说明内核没有按预期接管。返回一个**可识别**的码，
     * 让脚本能明确区分"机制失效"和"进程被正常终止"。 */
    printf("crash: FAIL —— 没有触发异常，内核接管路径未被验证\n");
    return 77;
}
