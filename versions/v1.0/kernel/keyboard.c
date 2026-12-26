/*
 * ReyNux Kernel — PS/2 键盘驱动（8042，IRQ1，scancode set 1 → ASCII）
 */
#include "reynux/kernel.h"

static const u8 scancode_to_ascii[128] = {
    0,0x1B,'1','2','3','4','5','6','7','8','9','0','-','=',0x08,
    0x09,'q','w','e','r','t','y','u','i','o','p','[',']','\n',0,
    'a','s','d','f','g','h','j','k','l',';','\'','`',0,'\\',
    'z','x','c','v','b','n','m',',','.','/',0,'*',0,' ',
    0,0,0,0,0,0,0,0,0,0,0,'7','8','9','-','4','5','6','+','1','2','3','0','.',
};
static int shift, ctrl, ext;

static void keyboard_irq(void *arg)
{
    (void)arg;
    u8 sc = inb(0x60);

    /* 0xE0 前缀：下一条 scancode 是扩展键（方向键 / Home / Del 之类）。
     * 原实现把 0xE0 当成"抬键"直接 return 掉了（0xE0 & 0x80 为真），于是
     * 方向键在系统里等于不存在。要跑全屏交互程序，必须把它翻出来。 */
    if (sc == 0xE0) { ext = 1; return; }
    if (ext) {
        ext = 0;
        if (!(sc & 0x80)) {                     /* 只处理按下，忽略抬键 */
            const char *seq = 0;
            switch (sc) {
            case 0x48: seq = "\x1b[A";  break;  /* Up    */
            case 0x50: seq = "\x1b[B";  break;  /* Down  */
            case 0x4D: seq = "\x1b[C";  break;  /* Right */
            case 0x4B: seq = "\x1b[D";  break;  /* Left  */
            case 0x47: seq = "\x1b[H";  break;  /* Home  */
            case 0x4F: seq = "\x1b[F";  break;  /* End   */
            case 0x49: seq = "\x1b[5~"; break;  /* PgUp  */
            case 0x51: seq = "\x1b[6~"; break;  /* PgDn  */
            case 0x53: seq = "\x1b[3~"; break;  /* Del   */
            default: break;
            }
            /* 统一成 ANSI 转义序列：串口那一侧的输入本来就是这种形式
             * （PC 终端 / PuTTY 直接发 \x1b[A），两条输入源在这里汇合，
             * 用户态只需要解析一种格式。 */
            if (seq) for (const char *p = seq; *p; p++) console_kbd_push(*p);
        }
        return;
    }

    if (sc & 0x80) {
        u8 brk = sc & 0x7F;
        if (brk == 0x2A || brk == 0x36) shift = 0;
        if (brk == 0x1D) ctrl = 0;
        return;
    }
    if (sc == 0x2A || sc == 0x36) { shift = 1; return; }
    if (sc == 0x1D) { ctrl = 1; return; }       /* 左 Ctrl */
    if (sc == 0x38 || sc == 0x45) return;       /* alt / numlk 忽略 */
    if (sc >= 128) return;
    u8 c = scancode_to_ascii[sc];
    if (!c) return;

    if (ctrl) {
        /* Ctrl+字母 → 控制字符：Ctrl+C=0x03 Ctrl+D=0x04 Ctrl+L=0x0C。
         * 串口终端本来就会直接发这几个字节，键盘这一路必须给出一致的
         * 结果 —— 否则"Ctrl+C 取消当前行"这种约定会因输入源而分叉。 */
        if (c >= 'a' && c <= 'z') { console_kbd_push((char)(c - 'a' + 1)); return; }
        if (c == '[') { console_kbd_push(0x1B); return; }
        if (c == '\\') { console_kbd_push(0x1C); return; }
        if (c == ']') { console_kbd_push(0x1D); return; }
    }
    if (shift && c >= 'a' && c <= 'z') c -= 32;
    else if (shift) {
        switch (c) {
        case '1': c='!'; break; case '2': c='@'; break; case '3': c='#'; break;
        case '4': c='$'; break; case '5': c='%'; break; case '6': c='^'; break;
        case '7': c='&'; break; case '8': c='*'; break; case '9': c='('; break;
        case '0': c=')'; break; case '-': c='_'; break; case '=': c='+'; break;
        case '[': c='{'; break; case ']': c='}'; break; case '\\': c='|'; break;
        case ';': c=':'; break; case '\'': c='"'; break; case '`': c='~'; break;
        case ',': c='<'; break; case '.': c='>'; break; case '/': c='?'; break;
        }
    }
    console_kbd_push((char)c);
}

void keyboard_init(void)
{
    /* 清空 8042 输出缓冲 */
    while (inb(0x64) & 1) (void)inb(0x60);
    shift = ctrl = ext = 0;
    irq_register(1, keyboard_irq, NULL);
    ioapic_mask(1, 0);   /* 解屏蔽 IRQ1 */
    klog(7,"[kbd] PS/2 keyboard on IRQ1\n");
}

/* /dev/console 设备读写回调 */
int console_dev_read(void *buf, u64 off, u64 len)
{
    (void)off;
    u8 *b = buf;
    u64 i = 0;
    for (; i < len; i++) {
        int c = console_getc();
        if (c < 0) break;
        b[i] = (u8)c;
        if (c == '\n') { i++; break; }   /* 行模式 */
    }
    return (int)i;
}
int console_dev_write(const void *buf, u64 off, u64 len)
{
    (void)off;
    const u8 *b = buf;
    for (u64 i = 0; i < len; i++) console_putc(b[i]);
    return (int)len;
}

/* /dev/kbd —— 原始模式读。
 *
 * 与 /dev/console 的分工：
 *   /dev/console 是**熟模式**（行缓冲、读到换行才返回）—— 给 login 和 shell 用。
 *   /dev/kbd     是**原始模式**（来一个字节返一个字节、不等换行、不回显）——
 *                给 fm / notepad 这类全屏交互程序用，方向键才有意义。
 * 阻塞语义：至少等到 1 个字节；之后把当前已排队的字节尽量一次取走，
 * 这样一串转义序列通常能在一次 read 里拿全，省掉用户态的拆包状态机。
 */
int console_dev_read_raw(void *buf, u64 off, u64 len)
{
    (void)off;
    if (!len) return 0;
    u8 *b = buf;
    int c = console_getc();            /* 阻塞到至少有一个字节 */
    if (c < 0) return 0;
    b[0] = (u8)c;
    u64 i = 1;
    while (i < len) {
        int n = console_trygetc();
        if (n < 0) break;
        b[i++] = (u8)n;
    }
    return (int)i;
}
