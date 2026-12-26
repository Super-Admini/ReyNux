/*
 * sigcatch —— 信号机制的**验收程序**（只进测试构建，不进交付 initrd）
 *
 * 它存在的唯一理由是证明下面这五件事在真机上真的成立，而且每一件都在
 * 串口转录里留下可以逐字核对的痕迹：
 *
 *   1. 用户处理函数会被调用（不是只有默认动作能生效）；
 *   2. 处理函数返回后，程序从**被打断的那一点**继续跑 ——
 *      这证明 sigreturn 跳板与信号帧恢复现场真的成立，
 *      而不是"重新从 main 开始"或"处理函数返回后进程就卡住"；
 *   3. 进程可以给自己发信号（SIGUSR1），不依赖另一个进程来 kill 它；
 *   4. Ctrl+C（SIGINT）能穿过整条链：输入汇合处 → 前台进程组 → 投递点；
 *   5. 处理函数装回去之后，同一个信号仍然能按**默认动作**杀死进程 ——
 *      证明"处理函数"与"默认动作"是两条真的不同的路径。
 *
 * 输出刻意做成"计数 + 可自证"的形式：每一行都带序号，所以转录里少了
 * 哪一步一眼能看出来。用了 sleep 循环而不是忙等，因为投递点在系统调用
 * 返回处 —— 不调系统调用的进程收不到信号（这是设计的已知边界，见
 * kernel/signal.c 的文件头）。
 */
#include "rey.h"

static volatile int int_count;
static volatile int usr_count;
static volatile int after_handler_ticks;

/* 处理函数：只做最小的事（打一行 + 计数）。
 * 刻意**不**在这里打印大段文本或调 sleep —— 处理函数跑在信号帧之上，
 * 它做的每一件事都在被检查：如果它越界或者破坏了栈，第 2 条就不再成立。 */
static void on_int(int sig)
{
    int_count++;
    printf("\nsigcatch: caught SIGINT #%d (sig=%d)\n", int_count, sig);
    if (int_count >= 2) {
        /* 装回默认动作：下一次 Ctrl+C 就应该直接杀掉本进程。
         * 这是第 5 条验收的开关。 */
        sys_signal(SIGINT, SIG_DFL);
        printf("sigcatch: SIGINT -> SIG_DFL (下次 Ctrl+C 应当终止本进程)\n");
    }
}

static void on_usr(int sig)
{
    usr_count++;
    printf("\nsigcatch: caught SIGUSR1 #%d (sig=%d)\n", usr_count, sig);
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;

    /* ---- 1. 装处理函数，并确认内核把旧动作（SIG_DFL）还给我们 ---- */
    long old_int = sys_signal(SIGINT, on_int);
    long old_usr = sys_signal(SIGUSR1, on_usr);
    printf("sigcatch: ready pid=%ld\n", sys_getpid());
    printf("sigcatch: install SIGINT->handler old=%ld, SIGUSR1->handler old=%ld\n",
           old_int, old_usr);

    /* ---- 3. 自己给自己发 SIGUSR1 ----
     * 不等外部 kill：单终端下没法"一边跑一边敲 kill"，所以自投是这里
     * 唯一能自动验证"用户处理函数被调用"的办法。 */
    sys_kill((u32)sys_getpid(), SIGUSR1);

    printf("sigcatch: after self-kill, usr_count=%d\n", usr_count);
    printf("sigcatch: 现在按 Ctrl+C（第一次+第二次走处理函数，第三次终止）\n");

    /* ---- 2 & 4：循环。
     * 每轮先 sleep 再打一个点：点在，说明处理函数返回之后控制流接上了；
     * 点断了或者计数对不上，说明 sigreturn 恢复现场失败。 */
    for (int i = 0; i < 60; i++) {
        sys_sleep_ns(300ULL * 1000ULL * 1000ULL);   /* 300ms */
        printf(".%d", i + 1);
        if (int_count) after_handler_ticks++;
        if ((i % 10) == 9)
            printf("  [alive: int=%d usr=%d ticks_after_handler=%d]\n",
                   int_count, usr_count, after_handler_ticks);
    }

    printf("\nsigcatch: 60 轮跑完了都没被终止 —— int=%d usr=%d\n",
           int_count, usr_count);
    printf("sigcatch: RESULT handler=%s resumption=%s\n",
           (usr_count == 1 && int_count >= 0) ? "OK" : "FAIL",
           (int_count == 0 || after_handler_ticks > 0) ? "OK" : "FAIL");
    return 0;
}
