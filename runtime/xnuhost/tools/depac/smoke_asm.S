// The arm64e instruction classes, each in a small function: used by smoke.c on a CPU with PAC (original code) and
// on one without (rewritten by depac_rewrite_code, or emulated from SIGILL). Everything returns plain values.
	.section .text.pactests,"ax"
	.arch armv8.3-a
	.global pt_start
pt_start:

	.global t_signauth          // x0 = pointer, x1 = modifier: sign and authenticate with the instruction key A, the data keys, the zero forms
t_signauth:
	mov	x9, x0
	pacia	x0, x1
	autia	x0, x1
	pacib	x0, x1
	autib	x0, x1
	pacda	x0, x1
	autda	x0, x1
	pacdb	x0, x1
	autdb	x0, x1
	paciza	x0
	autiza	x0
	pacizb	x0
	autizb	x0
	pacdza	x0
	autdza	x0
	pacdzb	x0
	autdzb	x0
	ret

	.global t_strip              // x0 = pointer: signed, then stripped
t_strip:
	mov	x1, #0x77
	pacia	x0, x1
	xpaci	x0
	pacda	x0, x1
	xpacd	x0
	ret

t_target1:
	mov	x0, #0x1234
	ret

	.global t_braa
t_braa:
	adr	x0, t_target1
	mov	x1, #5
	pacia	x0, x1
	braa	x0, x1               // tail call: t_target1 returns to our caller

t_braaz:
	adr	x0, t_target1
	paciza	x0
	braaz	x0

	.global t_braa_both
t_braa_both:
	paciasp
	stp	x29, x30, [sp, #-32]!
	str	x19, [sp, #16]
	mov	x19, #0
	adr	x2, t_braa_ret1
	mov	x1, #9
	pacib	x2, x1
	adr	x30, 1f
	brab	x2, x1
1:	add	x19, x19, x0
	adr	x2, t_target1
	paciza	x2
	adr	x30, 2f
	braaz	x2
2:	add	x19, x19, x0
	mov	x0, x19
	ldr	x19, [sp, #16]
	ldp	x29, x30, [sp], #32
	retaa

t_braa_ret1:
	mov	x0, #0x55
	ret

	.global t_blraa               // x0 = function pointer (plain): called through blraa, blrab, blraaz, blrabz
t_blraa:
	pacibsp
	stp	x29, x30, [sp, #-32]!
	stp	x19, x20, [sp, #16]
	mov	x19, x0
	mov	x20, #0
	mov	x1, #0x41
	mov	x0, x19
	pacia	x0, x1
	blraa	x0, x1
	add	x20, x20, x0
	mov	x0, x19
	pacib	x0, x1
	blrab	x0, x1
	add	x20, x20, x0
	mov	x0, x19
	paciza	x0
	blraaz	x0
	add	x20, x20, x0
	mov	x0, x19
	pacizb	x0
	blrabz	x0
	add	x20, x20, x0
	mov	x0, x20
	ldp	x19, x20, [sp, #16]
	ldp	x29, x30, [sp], #32
	retab

	.global t_ldra                // x0 = base of a qword array (qword i holds 100 + i), x1 = scratch: ldraa / ldrab, offsets that rewrite and that do not
t_ldra:
	mov	x9, x0
	mov	x10, #0
	pacdza	x0
	ldraa	x2, [x0, #16]          // rewrites to ldr (unsigned offset)
	add	x10, x10, x2
	mov	x0, x9
	pacdza	x0
	ldraa	x2, [x0, #8]!          // pre-index in range
	add	x10, x10, x2
	add	x10, x10, x0
	sub	x10, x10, x9
	add	x9, x9, #64
	mov	x0, x9
	pacdzb	x0
	ldrab	x2, [x0, #-16]         // negative within ldur's range
	add	x10, x10, x2
	mov	x0, x9
	pacdza	x0
	ldraa	x2, [x0, #-512]        // negative beyond ldur's -256: a trap, emulated
	add	x10, x10, x2
	mov	x0, x9
	pacdzb	x0
	ldrab	x2, [x0, #-24]!        // pre-index with a negative offset
	add	x10, x10, x2
	mov	x0, x9
	pacdza	x0
	add	x9, x9, #1024
	ldraa	x2, [x0, #-8]!         // writeback pointer returned too
	add	x10, x10, x2
	mov	x0, x10
	ret

	.global t_ldra_far            // x0 = pointer 1200 bytes below the qword to read: ldraa x2, [x0, #1200]!  (pre-index beyond 255: a trap)
t_ldra_far:
	pacdza	x0
	ldraa	x2, [x0, #1200]!
	sub	x1, x0, #1200
	mov	x0, x2
	ret

	.global t_pacga
t_pacga:
	pacga	x0, x0, x1
	cmp	x0, #0
	cset	x0, ne                   // not zero with PAC (a code) and with eor of two different values
	ret

	.global t_pacga_same
t_pacga_same:
	pacga	x2, x0, x1
	pacga	x3, x0, x1
	cmp	x2, x3
	cset	x0, eq
	ret

	.global t_ldapr
t_ldapr:
	ldapr	x1, [x0]
	ldaprb	w2, [x0]
	ldaprh	w3, [x0]
	ldapr	w4, [x0]
	add	x0, x1, x2
	add	x0, x0, x3
	add	x0, x0, x4
	ret

	.global pt_end
pt_end:
