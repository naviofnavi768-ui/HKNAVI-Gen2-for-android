// CRT helpers that call back into guest code, so they must run as guest code themselves.
// Regenerate ../guest_native.h with ./build.sh after editing.
typedef unsigned u32;
typedef unsigned char u8;

void vec_ctor(u8* p, u32 size, int count, void (*ctor)(void*), void (*dtor)(void*)) {
    (void)dtor;
    for (; count > 0; count--, p += size) ctor(p);
}

void vec_dtor(u8* p, u32 size, int count, void (*dtor)(void*)) {
    p += size * (u32)count;
    while (count-- > 0) { p -= size; dtor(p); }
}

// Heapsort: in place, no recursion, O(n log n) worst case
void guest_qsort(u8* base, u32 n, u32 w, int (*cmp)(const void*, const void*)) {
    if (n < 2) return;
    u32 start = n / 2, end = n;
    for (;;) {
        u32 root;
        if (start > 0) {
            root = --start;
        } else {
            if (--end == 0) return;
            u8 *a = base, *b = base + end * w;
            for (u32 i = 0; i < w; i++) { u8 t = a[i]; a[i] = b[i]; b[i] = t; }
            root = 0;
        }
        for (;;) {
            u32 child = root * 2 + 1;
            if (child >= end) break;
            if (child + 1 < end && cmp(base + child * w, base + (child + 1) * w) < 0) child++;
            u8 *a = base + root * w, *b = base + child * w;
            if (cmp(a, b) >= 0) break;
            for (u32 i = 0; i < w; i++) { u8 t = a[i]; a[i] = b[i]; b[i] = t; }
            root = child;
        }
    }
}

__attribute__((naked)) void guest_setjmp(void) {
    __asm__("stmia r0, {r4-r11, sp, lr}\n mov r0, #0\n bx lr\n");
}

__attribute__((naked)) void guest_longjmp(void) {
    __asm__("mov r2, r0\n movs r0, r1\n moveq r0, #1\n ldmia r2, {r4-r11, sp, lr}\n bx lr\n");
}
