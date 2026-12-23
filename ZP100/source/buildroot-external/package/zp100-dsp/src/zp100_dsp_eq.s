; zp100_dsp_eq.s - band EQ stages added to the stock ZP100 DSP program.
;
; This is our code, not Sonos code. The driver writes it into DSP memory at
; EQ_CODE when it boots the DSP and replaces the stock instruction at HOOK
; (st #9728,*sp(0x23), the first instruction after the stock filter chain)
; with "b EQ_CODE". It does that only after checking the stock words at HOOK
; and BIQUAD (see zdsp_eq_patch_ok()).
;
; The stage table holds {buffer, state, coefficients} per stage, ended by a
; zero buffer word. Each stage runs the stock double-precision biquad at
; BIQUAD in place on one 126-sample block of 32-bit samples:
;   y = (c0*x + c1*x1 + c2*x2 + c3*y1 + c4*y2) / 16384   (Q14, c3/c4 = -a1/-a2)
; Arguments go where the stock chain puts them for the same routine: A = input,
; *sp(0) = output, *sp(1) = state (8 words), *sp(2) = coefficients (5 words),
; *sp(3) = sample count. We are branched to, not called, so the stack is the
; stock function's own, at the same depth as its own filter calls. AR1 is the
; caller's (save-on-entry) register, so it is kept in EQ_SAVE.
;
; Build: tic54x-coff-as -o eq.o zp100_dsp_eq.s, then take .text words
; (tools/zp100-dsp-eq-gen.sh writes them into zp100_dsp_eq_code.h).

	.mmregs

EQ_SAVE		.set	0x02c0
EQ_DESC		.set	0x02c2
EQ_CODE		.set	0x0350
HOOK_RET	.set	0x3024
BIQUAD		.set	0x32ad
BLOCK		.set	126

	.text
	.global	eq_entry
eq_entry:
	mvmd	ar1, *(EQ_SAVE)
	stm	#EQ_DESC, ar1
eq_loop:
	ld	*ar1+, a		; buffer (input and output), 0 = end
	bc	eq_end, aeq
	stl	a, @0			; output
	ld	*ar1+, b
	stl	b, @1			; state
	ld	*ar1+, b
	stl	b, @2			; coefficients
	st	#BLOCK, @3
	call	BIQUAD			; A = input
	b	eq_loop
eq_end:
	mvdm	*(EQ_SAVE), ar1
	st	#9728, @0x23		; the stock instruction at HOOK
	b	HOOK_RET
