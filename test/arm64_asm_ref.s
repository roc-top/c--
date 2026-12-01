movz x3, #0x1234
movz x3, #0x1234, lsl #32
movk x3, #0xbeef, lsl #16
movn x4, #0x10, lsl #48
mov x5, x6
add x0, sp, #16
add sp, sp, #4095
sub sp, sp, #8
add x1, x2, #3, lsl #12
sub x1, x2, #3, lsl #12
add x7, x8, x9
add x7, sp, x9, uxtx
sub sp, sp, x16, uxtx
sub x7, x8, x9
and x7, x8, x9
orr x7, x8, x9
eor x7, x8, x9
mul x7, x8, x9
sdiv x7, x8, x9
udiv x7, x8, x9
msub x7, x8, x9, x10
lsl x7, x8, x9
lsr x7, x8, x9
asr x7, x8, x9
neg x7, x9
mvn x7, x9
cmp x8, x9
cmp x8, #0
cset w9, eq
cset w9, hs
cset w9, mi
cset w9, ls
cset w9, gt
cset w9, ge
cset w9, lt
cset w9, le
cset w9, lo
cset w9, hi
cset w9, ne
csel x11, xzr, x11, eq
ldr x9, [sp, #0x28]
ldr x9, [x10, #-8]
ldr w9, [sp, #4]
ldrb w9, [x10, #1]
ldrh w9, [x10, #2]
ldrsb x9, [x10, #1]
ldrsh x9, [x10, #2]
ldrsw x9, [x10, #4]
ldur x9, [x10, #-8]
ldur w9, [x10, #-3]
ldurb w9, [x10, #-1]
ldurh w9, [x10, #-2]
ldursb x9, [x10, #-1]
ldursh x9, [x10, #-2]
ldursw x9, [x10, #-4]
str x9, [sp, #0x28]
str w9, [sp, #4]
strb w9, [x10, #1]
strh w9, [x10, #2]
stur x9, [x10, #-8]
stur w9, [x10, #-4]
sturb w9, [x10, #-1]
sturh w9, [x10, #-2]
ldr d0, [sp, #8]
ldr s0, [sp, #4]
str d1, [sp, #8]
str s1, [sp, #4]
ldur d0, [x9, #-8]
ldur s0, [x9, #-4]
stur d0, [x9, #-8]
stur s0, [x9, #-4]
stp x29, x30, [sp, #-16]!
ldp x29, x30, [sp], #16
stp x0, x1, [sp, #16]
ldp x2, x3, [sp, #32]
stp xzr, xzr, [x9], #16
fadd d0, d0, d1
fadd s0, s0, s1
fsub d0, d0, d1
fsub s0, s0, s1
fmul d0, d0, d1
fmul s0, s0, s1
fdiv d0, d0, d1
fdiv s0, s0, s1
fneg d0, d0
fneg s0, s0
fcmp d0, d1
fcmp s0, s1
fmov w9, s0
fmov x9, d0
fmov s0, w9
fmov d0, x9
scvtf d0, x9
scvtf s0, x9
ucvtf d0, x9
ucvtf s0, x9
fcvtzs x9, d0
fcvtzs x9, s0
fcvt s0, d0
fcvt d0, s0
ret
brk #0
blr x16
nop
