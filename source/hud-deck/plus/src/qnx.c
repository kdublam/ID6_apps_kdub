/* SPDX-License-Identifier: MIT */
#include "qnx.h"

/* clang's EABI block helpers; QNX's libc.so.3 does not export them (st1ng, probe.cpp) */
#define HIDDEN __attribute__((visibility("hidden")))
HIDDEN void __aeabi_memcpy(void *d, const void *s, unsigned long n) { memcpy(d, s, n); }
HIDDEN void __aeabi_memcpy4(void *d, const void *s, unsigned long n) { memcpy(d, s, n); }
HIDDEN void __aeabi_memcpy8(void *d, const void *s, unsigned long n) { memcpy(d, s, n); }
HIDDEN void __aeabi_memset(void *d, unsigned long n, int c) { memset(d, c, n); }
HIDDEN void __aeabi_memset4(void *d, unsigned long n, int c) { memset(d, c, n); }
HIDDEN void __aeabi_memset8(void *d, unsigned long n, int c) { memset(d, c, n); }
HIDDEN void __aeabi_memclr(void *d, unsigned long n) { memset(d, 0, n); }
HIDDEN void __aeabi_memclr4(void *d, unsigned long n) { memset(d, 0, n); }
HIDDEN void __aeabi_memclr8(void *d, unsigned long n) { memset(d, 0, n); }

/* ---- a copy of every output line on a USB stick ----------------------------------------------------------------------
 * When a stick holds a file "hudsport.log" in its top folder (make an empty one on the PC, or: sport.sh usblog on), every
 * line the worker prints is appended to it as well: up to 4 MB per run. The sticks are looked for every 5 s while none is
 * found; a stick pulled out is let go at the next line. Only /fs/usb0..3 (NBT Evo's mount points, as NBTApp's and
 * MGD4096's guides find them): no directory scan, no network path that could block the worker. */
#define USB_LOG_MAX (4u << 20)
static const char *const k_usb_logs[] = { "/fs/usb0/hudsport.log", "/fs/usb1/hudsport.log", "/fs/usb2/hudsport.log",
                                          "/fs/usb3/hudsport.log" };
static volatile int g_usb_lock;
static int g_usb_idx = -1, g_usb_looked;
static u32 g_usb_look_us, g_usb_bytes;

static void usb_append(const char *s, unsigned long n)
{
    u32 now = now_us();
    int fd = -1, i;
    sl_lock(&g_usb_lock);
    if (g_usb_bytes < USB_LOG_MAX) {
        if (g_usb_idx >= 0) {
            fd = open(k_usb_logs[g_usb_idx], QNX_O_WRONLY | QNX_O_APPEND);
            if (fd < 0) { /* pulled out */
                g_usb_idx = -1;
                g_usb_look_us = now;
            }
        } else if (!g_usb_looked || now - g_usb_look_us >= 5000000u) {
            g_usb_looked = 1;
            g_usb_look_us = now;
            for (i = 0; i < (int)(sizeof k_usb_logs / sizeof k_usb_logs[0]) && fd < 0; i++) {
                fd = open(k_usb_logs[i], QNX_O_WRONLY | QNX_O_APPEND); /* no O_CREAT: only a stick that asks for it */
                if (fd >= 0)
                    g_usb_idx = i;
            }
        }
        if (fd >= 0) {
            if (write(fd, s, n) > 0)
                g_usb_bytes += (u32)n;
            if (g_usb_bytes >= USB_LOG_MAX)
                write(fd, "(hudsport: 4 MB written in this run, the rest only on the head unit)\n", 69);
            close(fd);
        }
    }
    sl_unlock(&g_usb_lock);
}

int usb_log_active(void) { return g_usb_idx >= 0; }

void out(const char *s)
{
    unsigned long n = 0;
    while (s[n])
        n++;
    if (n) {
        write(1, s, n);
        usb_append(s, n);
    }
}

u32 now_us(void)
{
    struct sl_timespec t;
    clock_gettime(QNX_CLOCK_MONOTONIC, &t);
    return (u32)t.sec * 1000000u + (u32)t.nsec / 1000u;
}

void ms1(char *b, u32 us)
{
    snprintf(b, 16, "%u.%u", us / 1000u, (us % 1000u) / 100u);
}

void sl_lock(volatile int *l)
{
#ifdef F15_QNX_GCC
    unsigned previous, retry;
    const unsigned locked = 1;
    do {
        __asm__ volatile ("1: ldrex %0, [%2]\n\t"
                          "strex %1, %3, [%2]\n\t"
                          "cmp %1, #0\n\t"
                          "bne 1b"
                          : "=&r" (previous), "=&r" (retry)
                          : "r" (l), "r" (locked) : "cc", "memory");
        if (previous)
            usleep(1000);
    } while (previous);
    SL_BARRIER();
#else
    while (__sync_lock_test_and_set(l, 1))
        usleep(1000);
#endif
}

#ifdef F15_QNX_GCC
void sl_unlock(volatile int *l) { SL_BARRIER(); *l = 0; }
#else
void sl_unlock(volatile int *l) { __sync_lock_release(l); }
#endif
