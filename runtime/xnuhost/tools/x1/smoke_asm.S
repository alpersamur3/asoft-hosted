// The arm64e.x1 instruction groups, each in a small function: used by smoke.c. Assembled by llvm-mc (binutils has no PAuth_LR).
	.section .text.x1tests,"ax"
	.global pt_start
pt_start:

	// PAuth_LR: each function signs x30 (or x17) with a PC as second modifier, saves it, calls, authenticates and returns x0 + n.
	.global t_retaa_imm
t_retaa_imm:
1:	paciasppc
	stp	x29, x30, [sp, #-16]!
	bl	t_leaf
	ldp	x29, x30, [sp], #16
	add	x0, x0, #1
	retaasppc 1b

	.global t_retab_reg
t_retab_reg:
1:	pacibsppc
	stp	x29, x30, [sp, #-16]!
	bl	t_leaf
	ldp	x29, x30, [sp], #16
	add	x0, x0, #2
	adr	x5, 1b
	retabsppc x5

	.global t_auta_imm
t_auta_imm:
1:	pacnbiasppc
	stp	x29, x30, [sp, #-16]!
	bl	t_leaf
	ldp	x29, x30, [sp], #16
	add	x0, x0, #3
	autiasppc 1b
	ret

	.global t_autb_reg
t_autb_reg:
1:	pacnbibsppc
	stp	x29, x30, [sp, #-16]!
	bl	t_leaf
	ldp	x29, x30, [sp], #16
	add	x0, x0, #4
	adr	x6, 1b
	autibsppc x6
	ret

	.global t_171615             // x0 = pointer, x1 = modifier: sign and authenticate x17, both keys
t_171615:
	mov	x17, x0
	mov	x16, x1
	adr	x15, t_171615
	pacia171615
	autia171615
	pacib171615
	autib171615
	mov	x0, x17
	ret

t_leaf:
	add	x0, x0, #0x100
	ret

	// CPA: x0, x1, x2 = a, b, c; x3 = out[8]
	.global t_cpa
t_cpa:
	addpt	x4, x0, x1
	addpt	x5, x0, x1, lsl #7
	subpt	x6, x0, x1, lsl #3
	maddpt	x7, x0, x1, x2
	msubpt	x8, x0, x1, x2
	stp	x4, x5, [x3]
	stp	x6, x7, [x3, #16]
	mov	x10, sp
	and	x9, x1, #0xfff
	addpt	x4, sp, x9, lsl #4          // extended register form
	sub	x4, x4, x10
	addpt	x5, sp, x9, lsl #5          // no one-word form with SP: emulated
	sub	x5, x5, x10
	stp	x8, x4, [x3, #32]
	sub	sp, sp, #64
	subpt	sp, sp, x9, lsl #7          // the same with SP written
	mov	x11, sp
	sub	x6, x10, x11
	mov	sp, x10
	str	x5, [x3, #48]
	str	x6, [x3, #56]
	ret

	// CSSC: x0, x1 = a, b; x2 = out[24]
	.global t_cssc
t_cssc:
	abs	x3, x0
	abs	w4, w0
	cnt	x5, x0
	cnt	w6, w0
	stp	x3, x4, [x2], #16
	stp	x5, x6, [x2], #16
	ctz	x3, x0
	ctz	w4, w0
	smax	x5, x0, x1
	smax	w6, w0, w1
	stp	x3, x4, [x2], #16
	stp	x5, x6, [x2], #16
	smin	x3, x0, x1
	smin	w4, w0, w1
	umax	x5, x0, x1
	umax	w6, w0, w1
	stp	x3, x4, [x2], #16
	stp	x5, x6, [x2], #16
	umin	x3, x0, x1
	umin	w4, w0, w1
	smax	x5, x0, #-3
	smin	w6, w0, #-128
	stp	x3, x4, [x2], #16
	stp	x5, x6, [x2], #16
	umax	x3, x0, #255
	umin	w4, w0, #200
	mov	x5, x0
	abs	x5, x5                      // rd == rn
	smax	x6, x0, xzr
	stp	x3, x4, [x2], #16
	stp	x5, x6, [x2], #16
	ret

	.global pt_end
pt_end:
