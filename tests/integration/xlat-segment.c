/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * XLAT must honor the address-size override and the FS/GS bases.  The two
 * halves of the buffer hold different bytes so an ignored override or an
 * untruncated base produces a wrong AL instead of a crash.
 */
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;

static struct {
    u8 a[256];
    u8 b[256];
} buf;

#ifndef __x86_64__
static u8 wide[0x10001];
#endif

#ifdef __x86_64__
static long syscall1(long n, long a)
{
    long ret;

    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a)
                     : "rcx", "r11", "memory");
    return ret;
}

static long syscall2(long n, long a, long b)
{
    long ret;

    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b)
                     : "rcx", "r11", "memory");
    return ret;
}

#define SYS_ARCH_PRCTL 158
#define SYS_EXIT 60
#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002

static int set_seg_base(int which, u64 base)
{
    return (int)syscall2(SYS_ARCH_PRCTL, which, (long)base);
}
#else
static long syscall1(long n, long a)
{
    long ret;

    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(n), "b"(a)
                     : "memory");
    return ret;
}

#define SYS_SET_THREAD_AREA 243
#define SYS_EXIT 1

struct user_desc {
    u32 entry_number;
    u32 base_addr;
    u32 limit;
    u32 seg_32bit:1;
    u32 contents:2;
    u32 read_exec_only:1;
    u32 limit_in_pages:1;
    u32 seg_not_present:1;
    u32 useable:1;
};

static int set_fs_base(u32 base)
{
    struct user_desc ud = {0};
    u32 sel;
    long ret;

    ud.entry_number = (u32)-1;
    ud.base_addr = base;
    ud.limit = 0xfffff;
    ud.seg_32bit = 1;
    ud.limit_in_pages = 1;
    ud.useable = 1;

    ret = syscall1(SYS_SET_THREAD_AREA, (long)&ud);
    if (ret) {
        return (int)ret;
    }

    sel = (ud.entry_number << 3) | 3;
    __asm__ volatile("movw %0, %%fs" : : "r"(sel));
    return 0;
}
#endif

static u8 xlat_default(u64 base, u8 idx)
{
    u8 al = idx;

    __asm__ volatile("xlatb" : "+a"(al) : "b"(base) : "memory");
    return al;
}

static int check_xlat_preserves_regs(u64 base, u8 idx, u8 expected)
{
#ifdef __x86_64__
    u64 hi = 0x1122334455667700UL;
#else
    u64 hi = 0x12345600UL;
#endif
    u64 ax = hi | idx;
    u64 bx = base;

    __asm__ volatile("xlatb" : "+a"(ax), "+b"(bx) : : "memory");
    return ax != (hi | expected) || bx != base;
}

static u8 xlat_ds(u64 base, u8 idx)
{
    u8 al = idx;

    __asm__ volatile("ds xlatb" : "+a"(al) : "b"(base) : "memory");
    return al;
}

static u8 xlat_fs(u64 base, u8 idx)
{
    u8 al = idx;

    __asm__ volatile("fs xlatb" : "+a"(al) : "b"(base) : "memory");
    return al;
}

#ifndef __x86_64__
/* Borrow the FS selector for DS only while executing XLAT. */
static u8 xlat_nonflat_ds(u32 base, u8 idx)
{
    __asm__ volatile("mov %%ds, %%dx\n\t"
                     "mov %%fs, %%cx\n\t"
                     "mov %%cx, %%ds\n\t"
                     "xlatb\n\t"
                     "mov %%dx, %%ds"
                     : "+a"(idx) : "b"(base) : "ecx", "edx", "memory");
    return idx;
}

static u8 xlat_fs_addr16(u64 base, u8 idx)
{
    u8 al = idx;

    __asm__ volatile("addr16 fs xlatb" : "+a"(al) : "b"(base) : "memory");
    return al;
}
#endif

#ifdef __x86_64__
static u8 xlat_gs(u64 base, u8 idx)
{
    u8 al = idx;

    __asm__ volatile("gs xlatb" : "+a"(al) : "b"(base) : "memory");
    return al;
}

static u8 xlat_addr32(u64 base, u8 idx)
{
    u8 al = idx;

    __asm__ volatile("addr32 xlatb" : "+a"(al) : "b"(base) : "memory");
    return al;
}

static u8 xlat_fs_addr32(u64 base, u8 idx)
{
    u8 al = idx;

    __asm__ volatile("addr32 fs xlatb" : "+a"(al) : "b"(base) : "memory");
    return al;
}
#endif

/* Linux places si_addr after three ints, aligned to pointer width. */
struct fault_info {
    int signo, error, code;
    unsigned long addr;
};

static void on_fault(int sig, struct fault_info *info, void *context)
{
    syscall1(SYS_EXIT, sig == 11 && info->code == 1 && info->addr == 0x7e ?
             0 : 1);
    __builtin_unreachable();
}

#ifdef __x86_64__
__attribute__((naked)) static void restore_signal(void)
{
    __asm__("mov $15, %eax; syscall");
}
#endif

static int check_addr32_wrap(void)
{
    static const struct {
        void (*handler)(int, struct fault_info *, void *);
        unsigned long flags;
        unsigned long restorer;
        unsigned long long mask;
    } action = {
#ifdef __x86_64__
        on_fault, 0x04000004 /* SA_RESTORER | SA_SIGINFO */,
        (unsigned long)restore_signal, 0
#else
        on_fault, 4 /* SA_SIGINFO */, 0, 0
#endif
    };
    long ret;

#ifdef __x86_64__
    register long size __asm__("r10") = 8;

    __asm__ volatile("syscall" : "=a"(ret)
                     : "a"(13), "D"(11), "S"(&action), "d"(0), "r"(size)
                     : "rcx", "r11", "memory");
#else
    __asm__ volatile("int $0x80" : "=a"(ret)
                     : "a"(174), "b"(11), "c"(&action), "d"(0), "S"(8)
                     : "memory");
#endif
    if (ret == 0) {
        /* The sum must wrap into the unmapped first page before the load. */
#ifdef __x86_64__
        xlat_addr32(0xffffffff, 0x7f);
#else
        xlat_default(0xffffffff, 0x7f);
#endif
    }
    return 1;
}

static void fail_exit(int code)
{
    syscall1(SYS_EXIT, code);
    for (;;) {
        __asm__ volatile("pause");
    }
}

void _start(void)
{
    u64 pa = (u64)(unsigned long)buf.a;
    u64 pb = (u64)(unsigned long)buf.b;
    u64 delta = pb - pa;
    int i;

    for (i = 0; i < 256; i++) {
        buf.a[i] = (u8)(i ^ 0xa5);
        buf.b[i] = (u8)(i ^ 0x5a);
    }

    for (i = 0; i < 256; i += 0x3f) {
        if (xlat_default(pa, (u8)i) != buf.a[i]) {
            fail_exit(2);
        }
        if (xlat_ds(pa, (u8)i) != buf.a[i]) {
            fail_exit(3);
        }
    }
    if (check_xlat_preserves_regs(pa, 0x3f, buf.a[0x3f])) {
        fail_exit(4);
    }

#ifdef __x86_64__
    if (set_seg_base(ARCH_SET_FS, (long)delta)) {
        fail_exit(5);
    }
    if (set_seg_base(ARCH_SET_GS, (long)delta)) {
        fail_exit(6);
    }

    for (i = 0; i < 256; i += 0x3f) {
        if (xlat_fs(pa, (u8)i) != buf.b[i]) {
            fail_exit(7);
        }
        if (xlat_gs(pa, (u8)i) != buf.b[i]) {
            fail_exit(8);
        }
        if (xlat_addr32(0x100000000ULL + pa, (u8)i) != buf.a[i]) {
            fail_exit(9);
        }
        if (xlat_fs_addr32(0x100000000ULL + pa, (u8)i) != buf.b[i]) {
            fail_exit(10);
        }
    }

    /*
     * In 64-bit mode with addr32, (EBX + AL) wraps at 32 bits before
     * adding the full 64-bit FS base.
     */
    if (set_seg_base(ARCH_SET_FS, (long)pb)) {
        fail_exit(11);
    }
    if (xlat_fs_addr32(0x1ffffffffULL, 1) != buf.b[0]) {
        fail_exit(12);
    }
#else
    if (set_fs_base((u32)delta)) {
        fail_exit(5);
    }
    if (xlat_nonflat_ds(pa, 1) != buf.b[1]) {
        fail_exit(6);
    }

    for (i = 0; i < 256; i += 0x3f) {
        if (xlat_fs(pa, (u8)i) != buf.b[i]) {
            fail_exit(7);
        }
    }

    /*
     * In 32-bit mode, adding the segment base to a negative 32-bit offset
     * must wrap the linear address modulo 2^32.
     */
    if (set_fs_base((u32)pb)) {
        fail_exit(8);
    }
    if (xlat_nonflat_ds((u32)(pa - pb), 1) != buf.a[1]) {
        fail_exit(9);
    }
    for (i = 0; i < 256; i += 0x3f) {
        if (xlat_fs((u32)(pa - pb), (u8)i) != buf.a[i]) {
            fail_exit(10);
        }
    }

    /*
     * BX + AL wraps at 64K before the FS base is added, and upper bits of
     * EBX are ignored.  wide[0x10000] holds a different byte so a missing
     * wrap reads the wrong value.
     */
    wide[0] = 0x42;
    wide[0x10000] = 0x99;
    if (set_fs_base((u32)(unsigned long)wide)) {
        fail_exit(11);
    }
    if (xlat_fs_addr16(0x1ffff, 1) != wide[0]) {
        fail_exit(12);
    }
#endif

    fail_exit(check_addr32_wrap());
}
