/*
 * ReyNux Kernel — CMOS 实时钟（RTC）
 *
 * 内核原先只有单调时钟（time.c 的 TSC/HPET 差分），能回答"过了多久"，
 * 回答不了"现在几点"。于是用户态的 date 只能显示开机时长 —— 那不是日期。
 * 这个文件补上真实墙上时钟。
 *
 * 硬件是 MC146818 兼容 RTC，两个端口：
 *   0x70  地址/控制（bit7 = NMI disable，其余 7 位是寄存器号）
 *   0x71  数据
 *
 * 三个必须处理的坑：
 *   1. **读的过程中时间会跳**。整点进位可能正好发生在读秒和读分之间，
 *      结果是 "12:59:60" 这种不存在的时刻。标准做法是连读两次，
 *      两次一致才采用。
 *   2. **BCD 还是二进制**。状态寄存器 B 的 bit2 说明格式；PC 上默认 BCD。
 *      直接按 ASCII 减 '0' 是最常见的错法。
 *   3. **12/24 小时制**。状态寄存器 B 的 bit1；12 小时制下小时寄存器
 *      bit7 是 PM 标志，且 12 AM 要读成 0 点。
 *
 * 时区：不处理，一律按 UTC 解释。RTC 里存的是本地时间（多数 PC 的默认），
 * 但内核没有时区数据库、用户态也没有，所以这里按"机器本地时间"直接折算成
 * 纪元秒 —— 语义是"把 RTC 显示的数字当作 UTC"。这在实现上是可判定的，
 * 比悄悄假设一个时区诚实。
 */
#include "reynux/kernel.h"

#define CMOS_ADDR 0x70
#define CMOS_DATA 0x71

static u8 cmos_read(u8 reg)
{
    outb(CMOS_ADDR, (u8)(0x80 | reg));   /* bit7=1：读期间不被打断（关 NMI）*/
    return inb(CMOS_DATA);
}

static int update_in_progress(void)
{
    return cmos_read(0x0A) & 0x80;       /* 状态寄存器 A: bit7 UIP */
}

static u8 bcd2bin(u8 v)
{
    return (u8)((v & 0x0F) + ((v >> 4) * 10));
}

typedef struct { u8 sec, min, hour, day, mon, year; } rtc_time;

static void rtc_read_raw(rtc_time *t)
{
    t->sec  = cmos_read(0x00);
    t->min  = cmos_read(0x02);
    t->hour = cmos_read(0x04);
    t->day  = cmos_read(0x07);
    t->mon  = cmos_read(0x08);
    t->year = cmos_read(0x09);
}

static int rtc_time_eq(const rtc_time *a, const rtc_time *b)
{
    return a->sec == b->sec && a->min == b->min && a->hour == b->hour &&
           a->day == b->day && a->mon == b->mon && a->year == b->year;
}

/* 民用历 → 天数（Howard Hinnant 的 days_from_civil）。
 * 用这个而不是"闰年判断 + 月长表 + 循环累加"：
 * 后者要额外处理 1900/2000 这类世纪闰年规则，边界写错就是 1900-02-29 崩掉。
 * 这个公式对任何年月都是闭式，零分支。 */
static i64 days_from_civil(i64 y, u32 m, u32 d)
{
    y -= (m <= 2);
    i64 era = (y >= 0 ? y : y - 399) / 400;
    u32 yoe = (u32)(y - era * 400);                       /* [0, 399] */
    u32 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;      /* [0, 146096] */
    return era * 146097 + (i64)doe - 719468;
}

/* 返回 Unix 纪元秒；RTC 不可用（年份明显不合理）时返回 0。 */
u64 rtc_unix_time(void)
{
    rtc_time a, b;
    int tries = 0;
    do {
        while (update_in_progress() && ++tries < 1000000) { }
        rtc_read_raw(&a);
        while (update_in_progress() && ++tries < 1000000) { }
        rtc_read_raw(&b);
        if (++tries > 2000000) break;
    } while (!rtc_time_eq(&a, &b) && tries < 2000000);

    u8 status_b = cmos_read(0x0B);
    int binary = status_b & 0x04;
    int h12    = !(status_b & 0x02);

    rtc_time t = b;
    u8 hour_raw = t.hour;
    if (!binary) {
        t.sec  = bcd2bin(t.sec);
        t.min  = bcd2bin(t.min);
        t.hour = (u8)(hour_raw & 0x7F);
        t.hour = bcd2bin(t.hour);
        t.day  = bcd2bin(t.day);
        t.mon  = bcd2bin(t.mon);
        t.year = bcd2bin(t.year);
    } else {
        t.hour = (u8)(hour_raw & 0x7F);
    }
    /* bit7 是 PM 标志：12 小时制下 12 AM = 0 点，PM 要 +12 */
    if (h12) {
        int pm = (hour_raw & 0x80) != 0;
        if (pm && t.hour < 12) t.hour = (u8)(t.hour + 12);
        if (!pm && t.hour == 12) t.hour = 0;
    }

    /* RTC 只给两位年份：00-69 → 2000-2069，70-99 → 1970-1999 */
    i64 year = t.year;
    year += (t.year < 70) ? 2000 : 1900;

    if (year < 2000 || year > 2200 || t.mon < 1 || t.mon > 12 ||
        t.day < 1 || t.day > 31 || t.hour > 23 || t.min > 59 || t.sec > 60)
        return 0;                      /* 读到的值不可信，宁可报 0 */

    i64 days = days_from_civil(year, t.mon, t.day);
    return (u64)(days * 86400 + (i64)t.hour * 3600 + (i64)t.min * 60 + t.sec);
}
