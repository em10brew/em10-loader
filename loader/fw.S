/* Glue between the firmware and the loader's C code.
 *
 * The firmware's compiler passes integers in d0/d1 and pointers in a0/a1 and
 * returns pointers in a0; GCC passes the first two arguments in d0/d1 (the
 * rest from (12,sp)) and reads pointers back from a0 or d0. Both keep d2, d3,
 * a2, a3. A firmware `call f,[regs],imm` builds f's frame at the call site
 * and f's `ret` tears it down, so every call below repeats exactly what the
 * firmware's own callers of that function write. `call` also stores the
 * return address at the caller's (sp), so each stub first steps sp past the
 * slot holding its own return address. */

	.text

/* ---- loader -> firmware ---- */

	.global _fw_fopen
_fw_fopen:			/* (path, mode) */
	add -4,sp
	mov d0,a0
	mov d1,a1
	call FW_FOPEN,[],4
	mov a0,d0
	add 4,sp
	rets

	.global _fw_fread
_fw_fread:			/* (buf, size, n, f) */
	mov d0,a0
	mov d1,d0
	mov (12,sp),d1
	mov (16,sp),a1
	add -4,sp
	call FW_FREAD,[d2,d3,a2,a3],24
	add 4,sp
	rets

	.global _fw_fwrite
_fw_fwrite:			/* (buf, size, n, f) */
	mov d0,a0
	mov d1,d0
	mov (12,sp),d1
	mov (16,sp),a1
	add -4,sp
	call FW_FWRITE,[d2,d3,a2,a3],24
	add 4,sp
	rets

	.global _fw_fclose
_fw_fclose:			/* (f) */
	add -4,sp
	mov d0,a0
	call FW_FCLOSE,[d2,a2,a3],16
	add 4,sp
	rets

	.global _fw_is_dir
_fw_is_dir:			/* (path) */
	add -4,sp
	mov d0,a0
	call FW_IS_DIR,[],8
	add 4,sp
	rets

	.global _fw_src_yc
_fw_src_yc:			/* (rec ctx, 64-byte descriptor out) */
	add -4,sp
	mov d0,a0
	mov d1,a1
	call FW_SRC_YC,[],4
	add 4,sp
	rets

	.global _fw_src_bayer
_fw_src_bayer:			/* (rec ctx, 64-byte descriptor out) */
	add -4,sp
	mov d0,a0
	mov d1,a1
	call FW_SRC_BAYER,[],4
	add 4,sp
	rets

	.global _fw_chroma_table
_fw_chroma_table:		/* (calc input) */
	add -4,sp
	mov d0,a0
	call FW_CHROMA_TABLE,[d2,d3,a2,a3],0x18
	mov a0,d0
	add 4,sp
	rets

	.global _fw_prop_get
_fw_prop_get:			/* (id) */
	add -4,sp
	call FW_PROP_GET,[],4
	add 4,sp
	rets

	.global _fw_dcache_flush
_fw_dcache_flush:		/* () as the firmware does it: interrupts locked around it */
	add -8,sp
	mov d2,(4,sp)
	mov 1,d0
	call FW_IRQ_LOCK,[d2],8
	mov d0,d2
	call FW_DCACHE_FLUSH,[d2],8
	mov d2,d0
	call FW_IRQ_UNLOCK,[d2],8
	mov (4,sp),d2
	add 8,sp
	rets

	.global _fw_lens_focus_post
_fw_lens_focus_post:		/* (request) */
	add -4,sp
	mov d0,a0
	call FW_LENS_FOCUS_POST,[a2,a3],0xc
	add 4,sp
	rets

	.global _fw_data87_update
_fw_data87_update:		/* (provider) */
	add -4,sp
	mov d0,a0
	call FW_DATA87_UPD,[],0
	add 4,sp
	rets

/* API 7: u32 fw_call(struct em_fwcall *c), any firmware function from a
 * plugin. The `call fn,[regs],imm` of fn's own callers is rebuilt by hand:
 * the return address at the slot sp points to (and in mdr, for a retf),
 * the registers of the mask below it in call's order, sp lowered by imm,
 * then a jump. fn's ret undoes exactly that and lands at 1:, sp back at the
 * slot. a2 holds c across it: fn either restores it from the mask or keeps
 * it like every callee does. The arguments for (4,sp) on sit above the slot.
 * Offsets: fn 0, regs 4, imm 5, d0 8, d1 12, a0 16, a1 20, stack 24, ret_a0 56. */
	.global _fw_call
_fw_call:
	movm [d2,d3,a2,a3],(sp)
	add -36,sp
	mov d0,a2
	mov (24,a2),d0
	mov d0,(4,sp)
	mov (28,a2),d0
	mov d0,(8,sp)
	mov (32,a2),d0
	mov d0,(12,sp)
	mov (36,a2),d0
	mov d0,(16,sp)
	mov (40,a2),d0
	mov d0,(20,sp)
	mov (44,a2),d0
	mov d0,(24,sp)
	mov (48,a2),d0
	mov d0,(28,sp)
	mov (52,a2),d0
	mov d0,(32,sp)
	mov 1f,d0
	mov d0,(sp)
	mov d0,mdr
	mov sp,a3
	/* lowered before the registers are stored under it: an interrupt
	 * pushes its frame at sp, over anything below */
	movbu (5,a2),d1
	mov sp,a0
	sub d1,a0
	mov a0,sp
	movbu (4,a2),d1
	btst 0x80,d1
	beq 2f
	add -4,a3
	mov d2,(a3)
2:	btst 0x40,d1
	beq 3f
	add -4,a3
	mov d3,(a3)
3:	btst 0x20,d1
	beq 4f
	add -4,a3
	mov a2,(a3)
4:	btst 0x10,d1
	beq 5f
	add -4,a3
	mov a3,(a3)
5:	mov (0,a2),a3
	mov (8,a2),d0
	mov (12,a2),d1
	mov (16,a2),a0
	mov (20,a2),a1
	jmp (a3)
1:	mov a0,(56,a2)
	ret [d2,d3,a2,a3],52

/* ---- firmware -> loader ----
 * SAVE/RESTORE keep every register the hooked code may still need (its
 * arguments, and mdr for functions that end in retf) around a GCC call;
 * (0..11,sp) of the frame is the GCC callee's return slot and argument homes. */

	.macro SAVE
	add -32,sp
	mov d0,(12,sp)
	mov d1,(16,sp)
	mov a0,(20,sp)
	mov a1,(24,sp)
	mov mdr,d0
	mov d0,(28,sp)
	mov (12,sp),d0
	.endm

	.macro RESTORE
	mov (28,sp),d0
	mov d0,mdr
	mov (12,sp),d0
	mov (16,sp),d1
	mov (20,sp),a0
	mov (24,sp),a1
	add 32,sp
	.endm

/* rec_ImgPro_Bayer2Ycc entry (ctx a0): a picture is about to be developed */
	.global _tr_develop
_tr_develop:
	SAVE
	mov a0,d0
	call _rec_on_develop,[],0
	RESTORE
	mov a0,a3
	clr d0
	movhu d0,(16,sp)
	jmp FW_DEVELOP_CONT

/* rec_ImgPro_Ycc2Jpeg entry (ctx a0): the YCbCr image is complete */
	.global _tr_jpeg
_tr_jpeg:
	SAVE
	mov a0,d0
	call _rec_on_jpeg,[],0
	RESTORE
	add -392,sp
	mov a0,a2
	jmp FW_JPEG_CONT

/* sub_7DE3E19C(level d0, name a0): the trace call at the top of every
 * rec_* function (the capture pipeline); diagnostics only */
	.global _tr_rectrace
_tr_rectrace:
	SAVE
	mov a0,d0
	call _rec_trace,[],0
	RESTORE
	mov a0,a2
	mov d0,d2
	call FW_RECTRACE_CALL,[],8
	jmp FW_RECTRACE_CONT

/* The e-Portrait route for plugins. sub_7DE46534(ctx a0) decides whether a
 * picture goes rec_ePortrait_make_image's way: develop into a YCbCr buffer
 * (Bayer2Ycc), find faces, smooth skin, encode it (Ycc2Jpeg). While a
 * plugin is active an ordinary still answers yes here, and the face and
 * skin steps are skipped for it, so the plugins get the developed image
 * between Bayer2Ycc and Ycc2Jpeg. */
	.global _tr_epsel
_tr_epsel:
	SAVE
	mov a0,d0
	call _eport_force,[],0
	cmp 0,d0
	bne 2f
	RESTORE
	.byte 0x9a, 0x40, 0xf1, 0x72, 0xf0, 0x66	/* mov 0x40,a2; add a0,a2; movhu (a2),d1 */
	jmp FW_EPSEL_CONT
2:	RESTORE
	mov 1,d0
	jmp FW_EPSEL_RET

/* rec_ePortrait_face_detect(ctx a0, u16 *faces a1): skipped for a forced
 * picture, reporting one face so the YCbCr image is encoded */
	.global _tr_face
_tr_face:
	SAVE
	mov a0,d0
	mov a1,d1
	call _eport_face,[],0
	cmp 0,d0
	bne 2f
	RESTORE
	.byte 0x47, 0x04, 0x93, 0xfa, 0x0f, 0xb0, 0x00	/* mov a1,(4,sp); mov a0,a3; mov (0xb0,a3),d3 */
	jmp FW_FACE_CONT
2:	RESTORE
	clr d0
	jmp FW_FACE_RET

/* rec_ePortrait_correction_exec(ctx a0): skin smoothing, skipped for a
 * forced picture */
	.global _tr_corr
_tr_corr:
	SAVE
	mov a0,d0
	call _eport_force,[],0
	cmp 0,d0
	bne 2f
	RESTORE
	.byte 0xf1, 0xd3, 0x9f, 0xb0, 0xf1, 0x6f	/* mov a0,d3; mov 0xb0,a3; add d3,a3 */
	jmp FW_CORR_CONT
2:	RESTORE
	clr d0
	jmp FW_CORR_RET

/* sub_7DE10D0B(job a0), called [d2,d3,a2,a3],0x20: the parameter library
 * fills the chroma part of the YC stage's register image. The original runs
 * in a frame of its own, then the plugins see the result. (0..11,sp) of this
 * frame are the nested calls' return and argument slots, so the job pointer
 * waits at (12,sp). */
	.global _tr_chroma
_tr_chroma:
	mov a0,(12,sp)
	call 1f,[d2,d3,a2,a3],0x20
	mov (12,sp),d0
	call _chroma_hook,[],0
	ret [d2,d3,a2,a3],0x20
1:	.byte 0x93, 0x8a, 0x0c, 0xf1, 0x5e	/* mov a0,a3; mov 0xc,d2; add a3,d2 */
	jmp FW_CHROMA_CONT

/* sub_7DDE0D09, cpu2: the last step of each of the image sequencer's
 * per-job-type functions (sub_7DDDB361 and five shorter ones; each runs its
 * modules' calc and writer functions first), called [a2],8 with
 * a0 = {ctx, ...}; ctx +4 the 0x434-byte parameter input, +8 the register
 * image, +48 the job code. Hands a0 to _ipdisp_pre, runs it, then to
 * _ipdisp_hook. a0 waits
 * in a2, which the nested call/ret preserves (the frame's only free word,
 * (0,sp), takes that call's return address). */
	.global _tr_ipdisp
_tr_ipdisp:
	mov a0,a2
	mov a0,d0
	call _ipdisp_pre,[],0
	mov a2,a0
	call 1f,[a2],8
	mov a2,d0
	call _ipdisp_hook,[],0
	ret [a2],8
1:	.byte 0xf0, 0x04, 0xf8, 0x44, 0x15	/* mov (a0),a1; movbu (21,a0),d1 */
	jmp FW_IPDISP_CONT

/* The idle loops of cpu1 and cpu2 (CPU1_Ddsp 0x7D9CA07F, CPU2_Ddsp
 * 0x7D9CA4CB; cpu0's is sub_7D9C19EA). Each pass serves cpu0's requests
 * (task start/stop, dispatch on/off, sleep on/off), then reads its "may
 * sleep" word and sleeps on (0x8040) = 8 if it is set. That read jumps here
 * instead: _idle_hook does one part of api_parallel's work and returns
 * nonzero while there is more, and then the pass ends as one that did not
 * sleep; with nothing to do the loop goes on as it was. */
	.global _tr_idle1
_tr_idle1:
	call _idle_hook,[],0
	cmp 0,d0
	bne 1f
	mov (0x8ff000a8),d0
	jmp FW_IDLE1_CHECK
1:	jmp FW_IDLE1_AWAKE

	.global _tr_idle2
_tr_idle2:
	call _idle_hook,[],0
	cmp 0,d0
	bne 1f
	mov (0x8ff000d4),d0
	jmp FW_IDLE2_CHECK
1:	jmp FW_IDLE2_AWAKE

/* api_rec_Notify_Rec_Mode_Change(), called [],4 on cpu0 when the shooting
 * mode or Picture Mode changes */
	.global _tr_modechg
_tr_modechg:
	SAVE
	call _mode_changed,[],0
	RESTORE
	.byte 0x80, 0x01, 0xfc, 0xdc, 0x2c, 0x84, 0xc6, 0x7d	/* mov 1,d0; mov 0x7dc6842c,a0 */
	jmp FW_MODECHG_CONT

/* A lens focus request's callback (loader.c focus_idle), called by the lens
 * task with `calls`: a0 = the request, d0 = status. */
	.global _tr_focus_cb
_tr_focus_cb:
	add -12,sp
	mov d0,d1
	mov a0,d0
	call _focus_done,[],0
	add 12,sp
	rets

/* The HTTP server's handler for a .cgi name that is in none of its tables
 * (do_cgi_not_support_cgi; the dispatcher 0x7E6F98B9 calls it with `calls`:
 * a0 = {connection}, a1 = the request text from the name on). cgi_unknown
 * takes the names the loader adds; for those the server then answers as it
 * does get_connectmode.cgi, which is in every mode's table. Both handlers
 * have their own prologue, so they are entered as the dispatcher would. */
	.global _tr_cgi
_tr_cgi:
	SAVE
	mov a1,d0
	call _cgi_unknown,[],0
	cmp 0,d0
	bne 1f
	RESTORE
	jmp FW_CGI_UNSUPPORTED
1:	RESTORE
	jmp FW_CGI_CONNECTMODE

/* patch.py picture-modes adds Picture Mode values 0x16-0x1F (PM_EXTRA there):
 * 0x16-0x1D (the splashes) develop as Natural (1), 0x1E (Raw Mono) as
 * Monotone (3), 0x1F (Flat) as Muted (2). PMBASE maps a new value in \r to
 * its base in place; PMBASE_ADJ leaves Flat alone, for the places that show
 * or edit a mode's adjustments, which Flat does not have. */
PM_FLAT = 0x1f

	.macro PMBASE_ADJ r
	cmp 0x16,\r
	bcs 9f
	cmp 0x1e,\r
	bhi 9f
	beq 8f
	mov 1,\r
	bra 9f
8:	mov 3,\r
9:
	.endm

	.macro PMBASE r
	cmp PM_FLAT,\r
	bne 7f
	mov 2,\r
7:	PMBASE_ADJ \r
	.endm

/* Super control panel, Picture Mode cell: the label code accepts the plain
 * modes (7, 0, 1, 2, 5, 3, 6) by a compare chain; these stubs also accept
 * the values patch.py picture-modes adds (0x16-0x1E). They replace the
 * chain's first two compares (d0 = the value). */
	.macro PMGATE name, ok, cont, last
	.global \name
\name:
	cmp 7,d0
	beq 1f
	cmp 0,d0
	beq 1f
	cmp 0x16,d0
	bcs 2f
	cmp \last,d0
	bhi 2f
1:	jmp \ok
2:	jmp \cont
	.endm

	PMGATE _tr_scp1, FW_SCP1_OK, FW_SCP1_CONT, PM_FLAT
	PMGATE _tr_scp2, FW_SCP2_OK, FW_SCP2_CONT, PM_FLAT
/* the same chain in front of the sharpness and contrast cells, which stay
 * empty for Flat as they do for the art filters */
	PMGATE _tr_scs1, FW_SCS1_OK, FW_SCS1_CONT, 0x1e
	PMGATE _tr_scc1, FW_SCC1_OK, FW_SCC1_CONT, 0x1e
	PMGATE _tr_scs2, FW_SCS2_OK, FW_SCS2_CONT, 0x1e
	PMGATE _tr_scc2, FW_SCC2_OK, FW_SCC2_CONT, 0x1e

/* Super control panel, the adjustment cells under Picture Mode: their
 * setting ids come from six-entry {value, id} tables, so a new value finds
 * none and the cells stay empty, so a new value is looked up as its base
 * mode. Replaces `mov (16,sp),a1; cmp 6,a1; beq;
 * jmp` after the value is read into (16,sp). */
/* Picture Mode's change callback (sub_7DB6EC2F) passes the value to
 * sub_7DB71AD3 (d0 store, d1 value), which has sub_7DB71654 collect that
 * mode's own settings into the 17 words at (4,sp) and then stores them as
 * the current adjustments: word 0 contrast (property 8), 1 sharpness (7),
 * 2 saturation (0x3B), 5 gradation (0x69: 0 Low Key, 1 Normal, 2 High Key,
 * 3 Auto), ... The new values take their base mode's, and Flat then gets
 * contrast, sharpness and saturation -2 (the menus' lowest) and Normal
 * gradation whatever Muted's are. Replays the 5 bytes the jmp replaces and
 * the call after them; _pm_value keeps the value across that call (cpu0's
 * settings code, one caller at a time). */
	.global _tr_pmadj
_tr_pmadj:
	mov d1,(_pm_value)
	PMBASE d1
	mov d0,d2
	extbu d2
	mov d2,d0
	mov sp,a0
	inc4 a0
	call FW_PMADJ_COLLECT,[d2,d3,a2,a3],0x58
	mov (_pm_value),d0
	cmp PM_FLAT,d0
	bne 1f
	mov -2,d0
	mov d0,(4,sp)
	mov d0,(8,sp)
	mov d0,(12,sp)
	mov 1,d0
	mov d0,(0x18,sp)
1:	jmp FW_PMADJ_CONT

	.global _tr_cpcell
_tr_cpcell:
	mov (16,sp),a1
	PMBASE_ADJ a1
	mov a1,(16,sp)
	cmp 6,a1
	bne 2f
	jmp FW_CPCELL_CUSTOM
2:	jmp FW_CPCELL_STD

/* top of FILEFGND's message loop (between two file requests) */
	.global _tr_file_idle
_tr_file_idle:
	SAVE
	call _file_idle,[],0
	RESTORE
	clr d0
	mov d0,(FW_FILE_CURMSG)
	jmp FW_FILE_LOOP_CONT

/* Homebrew screen data provider entry (provider a0) */
	.global _tr_fill
_tr_fill:
	SAVE
	mov a0,d0
	call _hb_fill,[],0
	RESTORE
	movm [d2,d3,a2,a3],(sp)
	add -68,sp
	jmp FW_FILL_CONT

/* Homebrew screen component ctor: its first insn calls the base ctor,
 * which returns `this` in a0 */
	.global _tr_hb_ctor
_tr_hb_ctor:
	call FW_HB_BASECTOR,[],4
	SAVE
	mov a0,d0
	call _hb_on_open,[],0
	RESTORE
	jmp FW_HB_CTOR_CONT

/* the component's vtable slot 0, run as the page closes */
	.global _tr_hb_close
_tr_hb_close:
	SAVE
	call _hb_on_close,[],0
	RESTORE
	jmp FW_HB_CLOSE

/* sub_7E226D52(d0), called [d2,d3,a2,a3],0x30-style by the GUI each time
 * it shows a new frame of the upper layers: hb_flip paints the Homebrew
 * page into the canvas about to be shown, then the first instruction
 * (mov imm32,a1) is replayed. */
	.global _tr_flip
_tr_flip:
	SAVE
	call _hb_flip,[],0
	RESTORE
	mov 0x7e45db70,a1
	jmp FW_FLIP_CONT

/* The Setup list controller's Up, Down, Right and Left (ctrl a0, called by
 * `calls`): while the Homebrew page is open hb_key takes them and the
 * controller sees 0 (nothing happened); otherwise the stock method runs
 * with every register as it was. */
	.macro KEY name, dir, stock
	.global \name
\name:
	SAVE
	mov a0,d0
	mov \dir,d1
	call _hb_key,[],0
	cmp 0,d0
	bne 1f
	RESTORE
	jmp \stock
1:	RESTORE
	clr d0
	rets
	.endm

	KEY _key_up, 0, FW_KEY_UP
	KEY _key_down, 1, FW_KEY_DOWN
	KEY _key_right, 2, FW_KEY_RIGHT
	KEY _key_left, 3, FW_KEY_LEFT

/* The handler for every other key (ctrl a0, event d0) of the list class
 * the Homebrew page uses: its init (sub_7E2D1476) stores 0x7E2D1D76 at
 * obj+0x44, after the Setup table's pointers were copied in, and that
 * store now names this. OK (0x900C) and MENU (0x900E) go to hb_key the
 * same way, the rest to the stock handler. */
	.global _key_other
_key_other:
	cmp 0x900c,d0
	beq 1f
	cmp 0x900e,d0
	beq 1f
	jmp FW_KEY_OTHER
1:	SAVE
	mov d0,d1
	add -0x9008,d1		/* OK 4, MENU 6 */
	mov a0,d0
	call _hb_key,[],0
	cmp 0,d0
	bne 2f
	RESTORE
	jmp FW_KEY_OTHER
2:	RESTORE
	clr d0
	rets
