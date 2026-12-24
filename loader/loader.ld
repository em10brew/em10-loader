/* The loader lives in the 0xFF padding at 0x7DC9D803-0x7DD00000 of block 00
 * (no code refers to it, nothing writes it at run time). Text and rodata run
 * from the cached view; data and bss are linked at the uncached view of the
 * same bytes (+0x40000000) because the menu and the capture path run on
 * different cores. bss is emitted as zeros so the image holds it. */

/* firmware entry points (tools/patch.py checks the bytes at the hooks) */
FW_FOPEN       = 0x7de9d8be;  /* fopen(path a0, mode a1) -> a0; call [],4 */
FW_FREAD       = 0x7de9da47;  /* fread(buf a0, size d0, n d1, f a1); [d2,d3,a2,a3],24 */
FW_FWRITE      = 0x7de9d941;  /* fwrite, same as fread */
FW_FCLOSE      = 0x7de9d8c7;  /* fclose(f a0); [d2,a2,a3],16 */
FW_IS_DIR      = 0x7de9e64e;  /* is_dir(path a0) -> d0; [],8 */
FW_SRC_YC      = 0x7de44e8e;  /* Ycc2Jpeg's source descriptor(ctx a0, out a1); [],4 */
FW_SRC_BAYER   = 0x7de44e9e;  /* the raw (Bayer) source descriptor, same shape; [],4 */
FW_DATA87_UPD  = 0x7e2db334;  /* refill data 0x87 and notify (provider a0); own prologue */
FW_KEY_UP      = 0x7e2d0d20;  /* list controller Up/Down/Right (ctrl a0) */
FW_KEY_DOWN    = 0x7e2d0d70;
FW_KEY_RIGHT   = 0x7e2d0dda;
FW_KEY_LEFT    = 0x7e2d0dd5;  /* mov 3,d0; retf: back out of the page */
FW_KEY_OTHER   = 0x7e2d1d76;  /* the Homebrew list's other-key handler (ctrl a0, event d0); obj+0x44 */
FW_FLIP_CONT   = 0x7e226d58;  /* sub_7E226D52 (show the GUI's new frame) after its first 6 bytes */
FW_HB_BASECTOR = 0x7e25d503;  /* base ctor of the Homebrew screen component */
FW_HB_CLOSE    = 0x7e2873e9;  /* its vtable slot 0, run when the page closes */
FW_DEVELOP_CONT = 0x7de40e00; /* rec_ImgPro_Bayer2Ycc after its first 5 bytes */
FW_JPEG_CONT   = 0x7de40efe;  /* rec_ImgPro_Ycc2Jpeg after its first 5 bytes */
FW_FILL_CONT   = 0x7e2db3bc;  /* Homebrew data provider after its first 5 bytes */
FW_HB_CTOR_CONT = 0x7e2873b6; /* Homebrew component ctor after its base-ctor call */
FW_FILE_LOOP_CONT = 0x7de9a29e; /* FILEFGND message loop after its first 7 bytes */
FW_FILE_CURMSG = 0x6074f71c;  /* FILEFGND's current-message pointer */
FW_RECTRACE_CALL = 0x7de3e97c; /* what the rec trace call calls first; [],8 */
FW_RECTRACE_CONT = 0x7de3e1a3; /* sub_7de3e19c after its first 7 bytes */
FW_EPSEL_CONT  = 0x7de4653a;  /* e-Portrait route test after its first 6 bytes */
FW_EPSEL_RET   = 0x7de46576;  /* its tail: exthu d0; retf [a2],4 */
FW_FACE_CONT   = 0x7de3edb1;  /* rec_ePortrait_face_detect after 7 bytes */
FW_FACE_RET    = 0x7de3ee5a;  /* its ret [d2,d3,a2,a3],0x30 */
FW_CORR_CONT   = 0x7de3ee63;  /* rec_ePortrait_correction_exec after 6 bytes */
FW_CORR_RET    = 0x7de3f081;  /* its ret [d2,d3,a2,a3],0x64 */
FW_CHROMA_TABLE = 0x7de10b0c; /* (calc input a0) -> a0: 100-byte chroma table or 0; [d2,d3,a2,a3],0x18 */
FW_CHROMA_CONT = 0x7de10d10;  /* sub_7DE10D0B (the YC stage's chroma registers) after 5 bytes */
FW_PROP_GET    = 0x7db93fb8;  /* camprop_get(id d0) -> d0; [],4 */
FW_MODECHG_CONT = 0x7dba0d44; /* api_rec_Notify_Rec_Mode_Change after 8 bytes */
FW_SCP1_OK     = 0x7e2e2979;  /* sub_7E2E292B: Picture Mode label for the plain modes */
FW_SCP1_CONT   = 0x7e2e2965;
FW_SCP2_OK     = 0x7e2e7578;  /* sub_7E2E752A: the same for the other panel */
FW_SCP2_CONT   = 0x7e2e7564;
FW_SCS1_OK = 0x7e2e2a97; /* sharpness cell, first panel */
FW_SCS1_CONT = 0x7e2e2a83;
FW_SCC1_OK = 0x7e2e2b52; /* contrast cell, first panel */
FW_SCC1_CONT = 0x7e2e2b3e;
FW_SCS2_OK = 0x7e2e767a; /* sharpness cell, other panel */
FW_SCS2_CONT = 0x7e2e7666;
FW_SCC2_OK = 0x7e2e7727; /* contrast cell, other panel */
FW_SCC2_CONT = 0x7e2e7713;
FW_IPDISP_CONT = 0x7dde0d0e;  /* sub_7DDE0D09 (end of each image job type) after 5 bytes */
FW_PMADJ_COLLECT = 0x7db71654; /* (store d0, mode d1, 17 words out a0): a mode's own adjustments; [d2,d3,a2,a3],0x58 */
FW_PMADJ_CONT  = 0x7db71add;  /* sub_7DB71AD3 (mode -> current adjustments) after that call */
FW_LENS_FOCUS_POST = 0x7dac0ab2; /* (request a0): queue a focus request for the lens task; [a2,a3],0xc */
FW_CGI_UNSUPPORTED = 0x7e6f9a26; /* do_cgi_not_support_cgi({connection} a0, request a1); own prologue */
FW_CGI_CONNECTMODE = 0x7e6f9a85; /* do_cgi_get_connectmode, the same */
FW_CPCELL_CUSTOM = 0x7e2d97d4; /* control panel cells: Custom, look up its base mode */
FW_CPCELL_STD  = 0x7e2d9885;  /* the same: every other mode */
FW_IRQ_LOCK    = 0x7d9c580c;  /* (d0) -> state; [d2],8 */
FW_IRQ_UNLOCK  = 0x7d9c5851;  /* (state d0); [d2],8 */
FW_IDLE1_CHECK = 0x7d9ca2a8;  /* CPU1_Ddsp: cmp 0,d0 (the may-sleep word); beq FW_IDLE1_AWAKE; sleep */
FW_IDLE1_AWAKE = 0x7d9ca2b9;  /* mov 1,d0: the pass did not sleep */
FW_IDLE2_CHECK = 0x7d9ca6fe;  /* CPU2_Ddsp, the same */
FW_IDLE2_AWAKE = 0x7d9ca716;
FW_DCACHE_FLUSH = 0x7d9dbdfa; /* write back and invalidate this core's data cache; [d2],8 */

ENTRY(_tr_develop)
SECTIONS
{
	.text 0x7dca0000 : {
		*(.text .text.*)
		*(.rodata .rodata.*)
		. = ALIGN(4);
	}
	_text_end = .;
	ASSERT(_text_end <= 0x7dcb0000, "loader text overflows its slot (picture-modes tables at 0x7dcb0000)")

	.data 0xbdcc0000 : AT(0x7dcc0000) {
		*(.data .data.* .sdata .sdata.*)
		*(.bss .bss.* .sbss .sbss.* COMMON)
		. = ALIGN(4);
	}
	_data_end = .;
	ASSERT(_data_end <= 0xbdcd0000, "loader data overflows its slot")

	/* the Homebrew page's glyphs and icons (read-only), in the rest of the
	 * data slot, through the cached view */
	.hbui ALIGN(_data_end - 0x40000000, 32) : {
		*(.hbui)
		. = ALIGN(4);
	}
	_hbui_end = .;
	ASSERT(_hbui_end <= 0x7dcd0000, "Homebrew page assets overflow the data slot (web-ui pieces at 0x7dcd0000)")
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
