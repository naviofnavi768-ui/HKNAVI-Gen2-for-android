@ The program does all floating point and division through coredll helpers. Running them as guest
@ code lets the JIT inline them as host instructions instead of leaving the JIT for every operation.
@ Only r0, r1 and r12 change, besides d0/d1, which the soft-float program never uses.
.syntax unified
.arch armv7-a
.arch_extension idiv
.fpu vfpv3
.arm
.macro fn name
.section .text.\name,"ax"
.endm
.macro loadd
    vmov d0, r0, r1
    vmov d1, r2, r3
.endm
.macro loads
    vmov s0, r0
    vmov s1, r1
.endm
.macro retd
    vmov r0, r1, d0
    bx lr
.endm
.macro rets
    vmov r0, s0
    bx lr
.endm
.macro cmpd name cond
fn \name
    loadd
    vcmp.f64 d0, d1
    vmrs APSR_nzcv, fpscr
    mov r0, #0
    mov\cond r0, #1
    bx lr
.endm
.macro cmps name cond
fn \name
    loads
    vcmp.f32 s0, s1
    vmrs APSR_nzcv, fpscr
    mov r0, #0
    mov\cond r0, #1
    bx lr
.endm
fn addd
    loadd
    vadd.f64 d0, d0, d1
    retd
fn subd
    loadd
    vsub.f64 d0, d0, d1
    retd
fn muld
    loadd
    vmul.f64 d0, d0, d1
    retd
fn divd                     @ x / 0 gives 0, as the host version always did
    orrs r12, r2, r3, lsl #1
    moveq r0, #0
    moveq r1, #0
    bxeq lr
    loadd
    vdiv.f64 d0, d0, d1
    retd
fn negd
    eor r1, r1, #0x80000000
    bx lr
fn fabs
    bic r1, r1, #0x80000000
    bx lr
fn sqrt
    vmov d0, r0, r1
    vsqrt.f64 d0, d0
    retd
fn adds
    loads
    vadd.f32 s0, s0, s1
    rets
fn subs
    loads
    vsub.f32 s0, s0, s1
    rets
fn muls
    loads
    vmul.f32 s0, s0, s1
    rets
fn divs
    lsls r12, r1, #1
    moveq r0, #0
    bxeq lr
    loads
    vdiv.f32 s0, s0, s1
    rets
fn negs
    eor r0, r0, #0x80000000
    bx lr
@ mi and ls are false for unordered operands, unlike lt and le
cmpd eqd eq
cmpd ned ne
cmpd ltd mi
cmpd led ls
cmpd gtd gt
cmpd ged ge
cmps eqs eq
cmps nes ne
cmps lts mi
cmps les ls
cmps gts gt
cmps ges ge
fn stoi
    vmov s0, r0
    vcvt.s32.f32 s0, s0
    rets
fn stou
    vmov s0, r0
    vcvt.u32.f32 s0, s0
    rets
fn itos
    vmov s0, r0
    vcvt.f32.s32 s0, s0
    rets
fn utos
    vmov s0, r0
    vcvt.f32.u32 s0, s0
    rets
fn stod
    vmov s0, r0
    vcvt.f64.f32 d0, s0
    retd
fn dtos
    vmov d0, r0, r1
    vcvt.f32.f64 s0, d0
    rets
fn dtoi
    vmov d0, r0, r1
    vcvt.s32.f64 s0, d0
    rets
fn dtou
    vmov d0, r0, r1
    vcvt.u32.f64 s0, d0
    rets
fn itod
    vmov s0, r0
    vcvt.f64.s32 d0, s0
    retd
fn utod
    vmov s0, r0
    vcvt.f64.u32 d0, s0
    retd
fn rt_sdiv                  @ r1 / r0, remainder in r1; dividing by 0 gives 0, 0
    sdiv r12, r1, r0
    cmp r0, #0
    mlsne r1, r12, r0, r1
    moveq r1, #0
    mov r0, r12
    bx lr
fn rt_udiv
    udiv r12, r1, r0
    cmp r0, #0
    mlsne r1, r12, r0, r1
    moveq r1, #0
    mov r0, r12
    bx lr
