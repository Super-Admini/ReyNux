/*
 * ReyaiOS 软件包 — hangman（猜词游戏）
 *
 * 用法:
 *     hangman            随机抽一个词
 *     hangman -w 词      指定要猜的词
 *
 * 和 base64 / calc 一样，这是"专门为 ReyaiOS 写的软件"：freestanding C、
 * 只依赖 ReyaiOS 运行库、编译成 ReyaiOS 的 ELF、由 pkg 安装。
 *
 * 词库是内建的（宏数组）而不是读文件：系统没有持久化存储，
 * 读 /usr/share/hangman/words 在重启后一定失败，而游戏不该因为
 * "数据文件不在"就开不起来。把数据编进二进制是这里唯一可靠的选择。
 *
 * 关于"随机"：内核没有熵源（没有 RDRAND 的使用、没有设备中断计时），
 * 所以这里用的是**可预测**的伪随机数（线性同余 + 调用时的单调时钟种子）。
 * 它保证"同一个词不会每次都出现"，但它不是密码学随机 ——
 * 这一点写在运行时的提示里，不假装。
 */
#include "rey.h"

static const char *WORDS[] = {
    "kernel", "scheduler", "interrupt", "paging", "virtual",
    "register", "syscall", "pipeline", "semaphore", "deadlock",
    "filesystem", "directory", "bootloader", "hypervisor", "firmware",
    "compiler", "allocator", "checksum", "protocol", "terminal",
};
#define NWORDS ((int)(sizeof(WORDS) / sizeof(WORDS[0])))

static u64 rng_state;

static u64 rng_next(void)
{
    /* 线性同余（glibc 的参数），只用 u64 乘加，不碰浮点 */
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return rng_state >> 33;
}

/* 画绞架：错误次数越多，画得越完整 */
static void draw(int wrong)
{
    static const char *stages[] = {
        "  +---+\n  |   |\n      |\n      |\n      |\n      |\n=========\n",
        "  +---+\n  |   |\n  O   |\n      |\n      |\n      |\n=========\n",
        "  +---+\n  |   |\n  O   |\n  |   |\n      |\n      |\n=========\n",
        "  +---+\n  |   |\n  O   |\n /|   |\n      |\n      |\n=========\n",
        "  +---+\n  |   |\n  O   |\n /|\\  |\n      |\n      |\n=========\n",
        "  +---+\n  |   |\n  O   |\n /|\\  |\n /    |\n      |\n=========\n",
        "  +---+\n  |   |\n  O   |\n /|\\  |\n / \\  |\n      |\n=========\n",
    };
    if (wrong < 0) wrong = 0;
    if (wrong > 6) wrong = 6;
    out_str(STDOUT_FILENO, stages[wrong]);
}

int main(int argc, char **argv)
{
    const char *word = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-w") && i + 1 < argc) word = argv[++i];
        else if (argv[i][0] != '-') word = argv[i];
    }

    /* 种子：单调时钟纳秒 + 进程号，避免同一秒内启动两次抽到同一个词 */
    rng_state = (u64)sys_time() ^ ((u64)sys_getpid() << 17) ^ 0x9E3779B97F4A7C15ULL;
    rng_next(); rng_next();            /* 丢掉前两个（线性同余的初值相关性强） */

    char secret[64];
    if (word) strlcpy(secret, word, sizeof(secret));
    else      strlcpy(secret, WORDS[rng_next() % (u64)NWORDS], sizeof(secret));

    usize slen = strlen(secret);
    char shown[64];
    memset(shown, 0, sizeof(shown));
    for (usize i = 0; i < slen; i++)
        shown[i] = (secret[i] == ' ' || secret[i] == '-') ? secret[i] : '_';

    char tried[64];
    memset(tried, 0, sizeof(tried));
    int ntried = 0;
    int wrong = 0;
    const int maxwrong = 6;

    out_line(STDOUT_FILENO, "ReyaiOS hangman -- guess a word (one letter at a time)");
    out_line(STDOUT_FILENO, "Note: this game picks words with a predictable PRNG, not cryptographic randomness.");

    for (;;) {
        out_char(STDOUT_FILENO, '\n');
        draw(wrong);
        printf("\n  Word: ");
        for (usize i = 0; i < slen; i++) {
            out_char(STDOUT_FILENO, shown[i]);
            out_char(STDOUT_FILENO, ' ');
        }
        printf("\n  Misses %d/%d   Guessed: ", wrong, maxwrong);
        for (int i = 0; i < ntried; i++) out_char(STDOUT_FILENO, tried[i]);
        out_char(STDOUT_FILENO, '\n');

        if (!strcmp(shown, secret)) {
            out_line(STDOUT_FILENO, "\nYou got it!");
            return 0;
        }
        if (wrong >= maxwrong) {
            printf("\nOut of guesses. The word was: %s\n", secret);
            return 1;
        }

        char line[64];
        int n = line_read_plain(STDIN_FILENO, line, sizeof(line));
        if (n < 0) { out_line(STDOUT_FILENO, "\n(input ended, quitting)"); return 1; }
        if (n == 0) continue;

        char g = 0;
        for (int i = 0; i < n; i++) {
            if (line[i] != ' ' && line[i] != '\t') { g = line[i]; break; }
        }
        if (!g) continue;
        if (g == '?') { out_line(STDOUT_FILENO, "Enter a single letter."); continue; }

        g = (char)to_lower((unsigned char)g);
        if (g < 'a' || g > 'z') {
            out_line(STDOUT_FILENO, "Only English letters are accepted.");
            continue;
        }
        if (strchr(tried, g)) {
            printf("'%c' was already guessed.\n", g);
            continue;
        }
        if (ntried < (int)sizeof(tried) - 1) tried[ntried++] = g;

        int hit = 0;
        for (usize i = 0; i < slen; i++) {
            if (to_lower((unsigned char)secret[i]) == g && shown[i] == '_') {
                shown[i] = secret[i];
                hit = 1;
            }
        }
        if (hit) {
            printf("Yes! '%c' is in the word.\n", g);
        } else {
            wrong++;
            printf("'%c' is not in the word.\n", g);
        }
    }
}
