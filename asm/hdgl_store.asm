; ============================================================================
; hdgl_store.asm  —  HDGL-SQL v0.3 store core, hand-written x86-64 (NASM)
;
; One source, two builds:
;   hosted  nasm -f elf64 hdgl_store.asm            Linux, raw syscalls, no libc
;   metal   %define HZ_METAL, %include into hdgl_router64.asm (after the GDTs)
;           strands live in disk sectors (ATA PIO), shell commands at the end
;
; It writes exactly the bytes the C build (src/zchg_store.c) writes:
;   strand files   v4 frames: 26-byte header + [type|ref|key|json] payload
;   signs.hdgl     one record per statement: its 32-byte sign
; and every statement is signed on its own: the bytes it wrote, each strand
; through four keyed lanes, then two nested keyed passes over the strands'
; results and the sign before it (see ONE SIGN PER STATEMENT). On open every
; statement is checked; any altered byte or a wrong secret: nothing loads,
; writes refused. A statement that did not finish is cut off.
;
; The substrate (hdgl_substrate.h): ring (a,b) with SCALE_PHI (a,b)->(a+b,a),
; tower s -> s^2 - 2 mod 2^61-1, words of 4 bytes little end. Plainly: a
; digital checksum keyed by a shared secret, not a cryptographic hash.
;
; Register use (hosted and internal): System V. Arguments rdi rsi rdx rcx r8
; r9, result rax, rbx rbp r12-r15 kept. phi-neutral: mov, not xor, to zero.
; ============================================================================

%define P61         0x1FFFFFFFFFFFFFFF
%define SF_VER      4
%define FRAME_STORE 8
%define MAXPAY      (1024*1024)
%define NSTR_MAX    64
%define WBUF_MAX    (65536*4)           ; early write of a strand buffer (unsealed)

; ── state block (one open store) ────────────────────────────────────────────
%define H_N         0       ; u32 strand count (power of two)
%define H_BAD       4       ; u8  did not match its signs: writes refused
%define H_ON        5       ; u8  signing in use (a secret is set)
%define H_DIRTY     6       ; u8  bytes written since the last sign
%define H_SECRET    8       ; ptr
%define H_SLEN      16      ; u64
%define H_STMT      24      ; u64 number of the last statement signed
%define H_BATCH     32      ; u32 statement depth
%define H_SEALFD    40      ; i64 signs.hdgl
%define H_INDEX     48      ; entries[cap]: phi (8), record* (8)
%define H_ICAP      56      ; u32
%define H_IUSED     60      ; u32
%define H_ACUR      64      ; arena bump pointer
%define H_AEND      72
%define H_CHUNKS    80      ; hosted: list of mapped chunks
%define H_TS        88      ; the running statement's time (0 = take it)
%define H_FD        96      ; i64[64]
%define H_KEY       608     ; each role's four keyed lanes: 3 x 4 x 32 bytes
%define H_VLEN      992     ; u64[64] bytes of each strand signed or being signed
%define H_PREV      1504    ; the last statement's sign (32)
%define H_FLEN      1536    ; u64 bytes of signs.hdgl in use
%define H_SST       1544    ; ptr: this statement's strand passes, SS_SIZE each
                            ; (1552..4703 free)
%define H_WB        4704    ; wbuf[64]: ptr, len, cap (24 bytes each)
%define H_LEN       6240    ; u64[64] strand lengths on disk
%define H_DIR       6752    ; store directory (512)
%define H_PATH      7264    ; scratch path (600)
%define H_MUT       7872    ; u64 records changed (put/del applied), ever
%define H_LOG       7880    ; ptr: change log, the last LOGCAP changed records (0 = off)
%define H_TMOVE     7888    ; u64 times a record changed its type
%define LOGCAP      65536
%define H_SIZE      20480               ; + the SQL context (hdgl_sql.asm) at 8192

; substrate register (32 bytes): a b s steps
%define C_A 0
%define C_B 8
%define C_S 16
%define C_STEPS 24
; four lanes (lane4) and a strand pass (sstrand)
%define L_PART  128         ; bytes of an unfinished word
%define L_NP    132
%define L_LEN   136         ; bytes taken in
%define S_START 144         ; where the strand's bytes start
%define S_ON    152         ; the statement wrote this strand
%define SS_SIZE 160
%define SG_HDR  16          ; "HDGLSIGN", u32 version 1, u32 strands

; record (128 bytes)
%define R_PHI   0
%define R_KEY   8
%define R_KLEN  16
%define R_JLEN  20
%define R_JSON  24
%define R_JCAP  32
%define R_KCAP  36
%define R_AUTH  40
%define R_TS    48
%define R_DEL   56
%define R_STR   57
%define R_TLEN  58
%define R_RLEN  59
%define R_TYPE  64
%define R_REF   96
%define R_STAG  116     ; u32 tag of the column snapshot the row is in (hdgl_sql.asm)
%define R_SROW  120     ; u32 its row there
%define R_SIZE  128

%define ERR        -1
%define ERR_NOTFND -4
%define ERR_SEAL   -5

%ifndef HZ_METAL
; ════════════════════════════════════════════════════════════════════════════
; hosted build
; ════════════════════════════════════════════════════════════════════════════
default rel
section .data
global hz_clock_ms
hz_clock_ms:    dq 0                    ; nonzero: use this time (tests)
section .rodata
%endif

%ifdef HZ_METAL
; ════════════════════════════════════════════════════════════════════════════
; metal build: a module of its own, loaded from the disk on the first "sql"
;   nasm -f bin -D HZ_METAL hdgl_store.asm -o hdgl_store.bin  (at LBA 2048)
; The runtime fills a vector with its own routines before the first call.
; ════════════════════════════════════════════════════════════════════════════
%define HZ_CODE     0xF00000
%define HZ_VEC      0xEFF000            ; com1_send, disk_read, disk_write, disk_flush
%define V_SEND      qword [HZ_VEC + 0]
%define V_READ      qword [HZ_VEC + 8]
%define V_WRITE     qword [HZ_VEC + 16]
%define V_FLUSH     qword [HZ_VEC + 24]
[BITS 64]
[ORG HZ_CODE]
%endif

hz_core:                                ; scope for every .hz_ label below
%ifdef HZ_METAL
.hz_head         db 'HSQL'              ; +0 magic
                 dd (hz_end - hz_core + 511) / 512   ; +4 sectors
                 jmp  near .hz_shell    ; +8 the entry: rsi = command line -> eax
%endif
.hz_magic        db 'HDGLSIGN'
.hz_lmagic       db 'HDGLSLOG'          ; metal: the sign log's length sector
.hz_sname        db 'signs.hdgl',0
.hz_names        db 'point',0,0,0,0,0,0,0,'line',0,0,0,0,0,0,0,0,'triangle',0,0,0,0
                 db 'tetrahedron',0,'pentachoron',0,'hexacross',0,0,0,'heptacube',0,0,0
                 db 'octacube',0,0,0,0
align 8
.hz_alpha        dq 0.3                 ; ZCHG_STORE_EMA_ALPHA
.hz_beta         dq 0.7                 ; 1 - alpha (the same double C folds)
.hz_one          dq 1.0
.hz_milli        dq 0.001
.hz_256          dq 256.0
.hz_inv256       dq 0.00390625

%ifndef HZ_METAL
section .text
%endif

; ════════════════════════════════════════════════════════════════════════════
; THE SUBSTRATE
; ════════════════════════════════════════════════════════════════════════════

; .hz_reset  rdi = u          (1,0) -> three SCALE_PHI -> s = a = L2 = 3
.hz_reset:
    mov  qword [rdi + C_A], 1
    mov  qword [rdi + C_B], 0
    mov  qword [rdi + C_S], 3           ; read off the ring: (1,0)->(1,1)->(2,1)->(3,2)
    mov  qword [rdi + C_STEPS], 0
    ret

; one word: rax = word; r8 a, r9 b, r10 s  (kept in registers across a run)
; clobbers rax rdx r11
%macro HZ_STEP 0
    lea  r8, [r8 + rax + 1]             ; a += w + 1
    lea  rax, [r8 + r9]                 ; SCALE_PHI
    mov  r9, r8
    mov  r8, rax
    mov  r11, P61
    mov  rax, r8
    and  rax, r11
    add  r10, rax
    mov  rax, r9
    and  rax, r11
    add  r10, rax                       ; s + (a & p) + (b & p)  < 2^63
    mov  rax, r10                       ; fold61
    and  rax, r11
    shr  r10, 61
    add  r10, rax
    cmp  r10, r11
    jb   %%f1
    sub  r10, r11
%%f1:
    mov  rax, r10                       ; AIR: s*s + p - 2, folded twice
    mul  r10
    lea  r10, [r11 - 2]
    add  rax, r10
    adc  rdx, 0
    shld rdx, rax, 3                    ; rdx = x >> 61
    and  rax, r11
    add  rax, rdx
    mov  rdx, rax
    shr  rdx, 61
    and  rax, r11
    add  rax, rdx
    cmp  rax, r11
    jb   %%f2
    sub  rax, r11
%%f2:
    mov  r10, rax
    lea  rax, [r8 + r9]                 ; SCALE_PHI
    mov  r9, r8
    mov  r8, rax
%endmacro

; .hz_absorb  rdi = u, rsi = p, rdx = n     whole words, then a zero-padded tail
.hz_absorb:
    push rbx
    push r12
    mov  r8,  [rdi + C_A]
    mov  r9,  [rdi + C_B]
    mov  r10, [rdi + C_S]
    mov  rcx, rdx
    shr  rcx, 2                         ; words
    mov  r12, rdx
    and  r12, 3                         ; tail bytes
    lea  rbx, [rcx + rcx]
    add  [rdi + C_STEPS], rbx
    test rcx, rcx
    jz   .ab_tail
.ab_loop:
    mov  eax, [rsi]
    add  rsi, 4
    HZ_STEP
    dec  rcx
    jnz  .ab_loop
.ab_tail:
    test r12, r12
    jz   .ab_done
    mov  eax, 0
    mov  ecx, 0
.ab_tb:
    movzx edx, byte [rsi + rcx]
    shl  edx, cl
    shl  edx, cl
    shl  edx, cl
    shl  edx, cl
    shl  edx, cl
    shl  edx, cl
    shl  edx, cl
    shl  edx, cl                        ; byte << 8k
    or   eax, edx
    inc  ecx
    cmp  rcx, r12
    jb   .ab_tb
    HZ_STEP
    add  qword [rdi + C_STEPS], 2
.ab_done:
    mov  [rdi + C_A], r8
    mov  [rdi + C_B], r9
    mov  [rdi + C_S], r10
    pop  r12
    pop  rbx
    ret

; .hz_len_in  rdi = u, rsi = n      eight bytes, little end
.hz_len_in:
    sub  rsp, 8
    mov  [rsp], rsi
    mov  rsi, rsp
    mov  edx, 8
    call .hz_absorb
    add  rsp, 8
    ret

; .hz_squeeze  rdi = u, rsi = out, rdx = n     7 bytes a tower step
.hz_squeeze:
    push rbx
    push r12
    mov  r8,  [rdi + C_A]
    mov  r9,  [rdi + C_B]
    mov  r10, [rdi + C_S]
    mov  r11, P61
    mov  rbx, rdx                       ; bytes left
.sq_loop:
    test rbx, rbx
    jz   .sq_done
    lea  rax, [r8 + r9]                 ; SCALE_PHI
    mov  r9, r8
    mov  r8, rax
    inc  qword [rdi + C_STEPS]
    mov  rax, r8                        ; s = fold61(s + (a & p))
    and  rax, r11
    add  r10, rax
    mov  rax, r10
    and  rax, r11
    shr  r10, 61
    add  r10, rax
    cmp  r10, r11
    jb   .sq_f1
    sub  r10, r11
.sq_f1:
    mov  rax, r10                       ; AIR
    mul  r10
    lea  rcx, [r11 - 2]
    add  rax, rcx
    adc  rdx, 0
    shld rdx, rax, 3
    and  rax, r11
    add  rax, rdx
    mov  rdx, rax
    shr  rdx, 61
    and  rax, r11
    add  rax, rdx
    cmp  rax, r11
    jb   .sq_f2
    sub  rax, r11
.sq_f2:
    mov  r10, rax
    mov  ecx, 7
.sq_out:
    mov  [rsi], al
    inc  rsi
    shr  rax, 8
    dec  rbx
    jz   .sq_done
    dec  ecx
    jnz  .sq_out
    jmp  .sq_loop
.sq_done:
    mov  [rdi + C_A], r8
    mov  [rdi + C_B], r9
    mov  [rdi + C_S], r10
    pop  r12
    pop  rbx
    ret


; ── four chains side by side ───────────────────────────────────────────────
; The tower's square is a long dependent chain; four independent chains let
; the CPU overlap them. Each chain takes exactly the steps it takes alone.
%macro HZ_STEP4 3                       ; %1 = k, %2 = a reg, %3 = s reg
    mov  rdi, [rsp + 32 + 8*%1]
    mov  eax, [rdi + rbp]
    lea  %2, [%2 + rax + 1]             ; a += w + 1
    mov  rsi, [rsp + 8*%1]
    lea  rax, [%2 + rsi]                ; SCALE_PHI
    mov  [rsp + 8*%1], %2
    mov  rsi, %2
    mov  %2, rax
    and  rax, rbx                       ; s += (a & p) + (b & p)
    add  %3, rax
    and  rsi, rbx
    add  %3, rsi
    mov  rax, %3                        ; fold61
    and  rax, rbx
    shr  %3, 61
    add  %3, rax
    mov  rax, %3
    sub  rax, rbx
    cmovae %3, rax
    mov  rax, %3                        ; AIR
    mul  %3
    lea  rsi, [rbx - 2]
    add  rax, rsi
    adc  rdx, 0
    shld rdx, rax, 3
    and  rax, rbx
    add  rax, rdx
    mov  rdx, rax
    shr  rdx, 61
    and  rax, rbx
    add  rax, rdx
    mov  rdx, rax
    sub  rdx, rbx
    cmovae rax, rdx
    mov  %3, rax
    mov  rsi, [rsp + 8*%1]              ; SCALE_PHI
    lea  rax, [%2 + rsi]
    mov  [rsp + 8*%1], %2
    mov  %2, rax
%endmacro

; .hz_absorb4  rdi = chain*[4], rsi = data*[4], rdx = words (whole words of each)
.hz_absorb4:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    sub  rsp, 104                       ; b[4] +0, q[4] +32, chain[4] +64, words +96
    mov  [rsp + 96], rdx
    mov  ecx, 0
.a4_ld:
    mov  rax, [rdi + rcx*8]
    mov  [rsp + 64 + rcx*8], rax
    mov  rdx, [rax + C_B]
    mov  [rsp + rcx*8], rdx
    mov  rdx, [rsi + rcx*8]
    mov  [rsp + 32 + rcx*8], rdx
    inc  ecx
    cmp  ecx, 4
    jb   .a4_ld
    mov  rax, [rsp + 64]
    mov  r8,  [rax + C_A]
    mov  r12, [rax + C_S]
    mov  rax, [rsp + 72]
    mov  r9,  [rax + C_A]
    mov  r13, [rax + C_S]
    mov  rax, [rsp + 80]
    mov  r10, [rax + C_A]
    mov  r14, [rax + C_S]
    mov  rax, [rsp + 88]
    mov  r11, [rax + C_A]
    mov  r15, [rax + C_S]
    mov  rbx, P61
    mov  rcx, [rsp + 96]
    mov  rbp, 0                         ; byte offset into each input
    test rcx, rcx
    jz   .a4_st
.a4_loop:
    push rcx
    add  rsp, 8                         ; (the step macro addresses rsp: keep it put)
    HZ_STEP4 0, r8,  r12
    HZ_STEP4 1, r9,  r13
    HZ_STEP4 2, r10, r14
    HZ_STEP4 3, r11, r15
    sub  rsp, 8
    pop  rcx
    add  rbp, 4
    dec  rcx
    jnz  .a4_loop
.a4_st:
    mov  rcx, [rsp + 96]
    add  rcx, rcx                       ; steps taken
    mov  rax, [rsp + 64]
    mov  [rax + C_A], r8
    mov  [rax + C_S], r12
    mov  rax, [rsp + 72]
    mov  [rax + C_A], r9
    mov  [rax + C_S], r13
    mov  rax, [rsp + 80]
    mov  [rax + C_A], r10
    mov  [rax + C_S], r14
    mov  rax, [rsp + 88]
    mov  [rax + C_A], r11
    mov  [rax + C_S], r15
    mov  edx, 0
.a4_sb:
    mov  rax, [rsp + 64 + rdx*8]
    mov  rsi, [rsp + rdx*8]
    mov  [rax + C_B], rsi
    add  [rax + C_STEPS], rcx
    inc  edx
    cmp  edx, 4
    jb   .a4_sb
    add  rsp, 104
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret

; ════════════════════════════════════════════════════════════════════════════
; ONE SIGN PER STATEMENT
; ════════════════════════════════════════════════════════════════════════════
; Every statement gets its own 32-byte sign over exactly the bytes it wrote,
; chained to the sign before it, appended to signs.hdgl. The same steps as
; src/zchg_store.c ("one sign per statement"):
;   strand pass   four lanes keyed (secret, INNER, lane), then (strand, start),
;                 take the strand's bytes of the statement; 32 bytes out
;   inner pass    four lanes keyed (secret, COMB, lane), then (number, k),
;                 take the previous sign and each (strand, start, length, 32)
;   outer pass    four lanes keyed (secret, OUTER, lane), then (number),
;                 take the inner 32 bytes; their 32 bytes are the sign
; A lane takes the zero-padded tail, the length and four blank words before
; it is read (8 bytes a lane).

; .hz_keys  rdi = H      each role's four lanes after the secret and (role, lane)
.hz_keys:
    push rbx
    push rbp
    push r12
    mov  rbx, rdi
    mov  ebp, 0                         ; (role - 1) * 4 + lane
.ky_l:
    cmp  ebp, 12
    jae  .ky_d
    mov  r12, rbp
    shl  r12, 5
    lea  r12, [rbx + H_KEY + r12]
    mov  rdi, r12
    call .hz_reset
    mov  rdi, r12
    mov  rsi, [rbx + H_SLEN]
    call .hz_len_in
    mov  rdi, r12
    mov  rsi, [rbx + H_SECRET]
    mov  rdx, [rbx + H_SLEN]
    call .hz_absorb
    mov  esi, ebp
    shr  esi, 2
    inc  esi                            ; role
    shl  esi, 8
    mov  eax, ebp
    and  eax, 3                         ; lane
    or   esi, eax
    mov  rdi, r12
    call .hz_len_in
    inc  ebp
    jmp  .ky_l
.ky_d:
    pop  r12
    pop  rbp
    pop  rbx
    ret

; .hz_l4_ptrs  rdi = lanes (4 x 32 bytes), rsi = out ptr[4]
.hz_l4_ptrs:
    mov  [rsi], rdi
    lea  rax, [rdi + 32]
    mov  [rsi + 8], rax
    lea  rax, [rdi + 64]
    mov  [rsi + 16], rax
    lea  rax, [rdi + 96]
    mov  [rsi + 24], rax
    ret

; .hz_l4_same  rdi = lanes, rsi = p, rdx = words     the same words into all four lanes
.hz_l4_same:
    sub  rsp, 72                        ; lane ptr[4] +0, q[4] +32
    mov  [rsp + 32], rsi
    mov  [rsp + 40], rsi
    mov  [rsp + 48], rsi
    mov  [rsp + 56], rsi
    mov  [rsp + 64], rdx
    mov  rsi, rsp
    call .hz_l4_ptrs
    mov  rdi, rsp
    lea  rsi, [rsp + 32]
    mov  rdx, [rsp + 64]
    call .hz_absorb4
    add  rsp, 72
    ret

; .hz_l4_init  rdi = L, rsi = key lanes (128 bytes), rdx = words (u64[]), ecx = count (1 or 2)
.hz_l4_init:
    push rbx
    sub  rsp, 16
    mov  rbx, rdi
    mov  rax, [rdx]
    mov  [rsp], rax
    mov  rax, 0
    cmp  ecx, 2
    jb   .li_1
    mov  rax, [rdx + 8]
.li_1:
    mov  [rsp + 8], rax
    push rcx
    push rcx
    mov  rdi, rbx
    mov  edx, 128
    call .hz_memcpy                     ; the keyed lanes
    pop  rcx
    pop  rcx
    mov  dword [rbx + L_NP], 0
    mov  qword [rbx + L_LEN], 0
    mov  rdi, rbx
    mov  rsi, rsp
    lea  edx, [rcx + rcx]               ; two words a u64
    call .hz_l4_same
    add  rsp, 16
    pop  rbx
    ret

; .hz_l4_feed  rdi = L, rsi = p, rdx = n
.hz_l4_feed:
    push rbx
    push r12
    push r13
    mov  rbx, rdi
    mov  r12, rsi
    mov  r13, rdx
    add  [rbx + L_LEN], rdx
    cmp  dword [rbx + L_NP], 0
    je   .lf_words
.lf_p:
    mov  ecx, [rbx + L_NP]
    cmp  ecx, 4
    jae  .lf_pf
    test r13, r13
    jz   .lf_ret
    mov  al, [r12]
    mov  [rbx + L_PART + rcx], al
    inc  dword [rbx + L_NP]
    inc  r12
    dec  r13
    jmp  .lf_p
.lf_pf:
    mov  rdi, rbx
    lea  rsi, [rbx + L_PART]
    mov  edx, 1
    call .hz_l4_same
    mov  dword [rbx + L_NP], 0
.lf_words:
    mov  rdx, r13
    shr  rdx, 2
    jz   .lf_tail
    mov  rdi, rbx
    mov  rsi, r12
    lea  rax, [rdx*4]
    add  r12, rax
    and  r13, 3
    call .hz_l4_same
.lf_tail:
    test r13, r13
    jz   .lf_ret
    mov  ecx, [rbx + L_NP]
    mov  al, [r12]
    mov  [rbx + L_PART + rcx], al
    inc  dword [rbx + L_NP]
    inc  r12
    dec  r13
    jmp  .lf_tail
.lf_ret:
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_l4_final  rdi = L, rsi = out32      (L unchanged)
.hz_l4_final:
    push rbx
    push r12
    push r13
    sub  rsp, 160                       ; lanes copy +0 (128), words +128 (32)
    mov  rbx, rdi
    mov  r12, rsi
    mov  rdi, rsp
    mov  rsi, rbx
    mov  edx, 128
    call .hz_memcpy
    mov  qword [rsp + 128], 0
    mov  qword [rsp + 136], 0
    mov  qword [rsp + 144], 0
    mov  qword [rsp + 152], 0
    mov  r13d, 0                        ; o
    mov  ecx, [rbx + L_NP]
    test ecx, ecx
    jz   .lz_len
    mov  eax, [rbx + L_PART]
    mov  edx, 1                         ; keep only the np bytes: the zero-padded tail
    shl  ecx, 3
    shl  rdx, cl
    dec  rdx
    and  rax, rdx
    mov  [rsp + 128], eax
    mov  r13d, 4
.lz_len:
    mov  rax, [rbx + L_LEN]
    mov  [rsp + 128 + r13], rax
    mov  rdi, rsp
    lea  rsi, [rsp + 128]
    lea  edx, [r13 + 24]
    shr  edx, 2
    call .hz_l4_same
    mov  r13d, 0
.lz_sq:
    mov  rdi, r13
    shl  rdi, 5
    add  rdi, rsp
    lea  rsi, [r12 + r13*8]
    mov  edx, 8
    call .hz_squeeze
    inc  r13d
    cmp  r13d, 4
    jb   .lz_sq
    add  rsp, 160
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_sign_of  rdi = H, rsi = prev32, rdx = record body, ecx = k, r8 = strand outputs (32 k), r9 = out32
.hz_sign_of:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    sub  rsp, 216                       ; L +0 (160), w +160 (16), inner +176 (32), out +208
    mov  rbx, rdi
    mov  r12, rsi
    mov  r13, rdx
    mov  r14d, ecx
    mov  r15, r8
    mov  [rsp + 208], r9
    mov  rax, [r13]
    mov  [rsp + 160], rax               ; the statement number
    mov  [rsp + 168], r14               ; k
    mov  rdi, rsp
    lea  rsi, [rbx + H_KEY + 128]       ; COMB
    lea  rdx, [rsp + 160]
    mov  ecx, 2
    call .hz_l4_init
    mov  rdi, rsp
    mov  rsi, r12
    mov  edx, 32
    call .hz_l4_feed
    mov  ebp, 0
.so_e:
    cmp  ebp, r14d
    jae  .so_in
    mov  rdi, rsp
    imul rsi, rbp, 20
    lea  rsi, [r13 + 12 + rsi]          ; strand, start, length
    mov  edx, 20
    call .hz_l4_feed
    mov  rdi, rsp
    mov  rsi, rbp
    shl  rsi, 5
    add  rsi, r15
    mov  edx, 32
    call .hz_l4_feed
    inc  ebp
    jmp  .so_e
.so_in:
    mov  rdi, rsp
    lea  rsi, [rsp + 176]
    call .hz_l4_final
    mov  rdi, rsp
    lea  rsi, [rbx + H_KEY + 256]       ; OUTER
    lea  rdx, [rsp + 160]
    mov  ecx, 1
    call .hz_l4_init
    mov  rdi, rsp
    lea  rsi, [rsp + 176]
    mov  edx, 32
    call .hz_l4_feed
    mov  rdi, rsp
    mov  rsi, [rsp + 208]
    call .hz_l4_final
    add  rsp, 216
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret

; .hz_sstrand_begin  rdi = H, rsi = x (sstrand), edx = strand, rcx = start
.hz_sstrand_begin:
    push rbx
    sub  rsp, 16
    mov  rbx, rsi
    mov  eax, edx
    mov  [rsp], rax
    mov  [rsp + 8], rcx
    mov  [rbx + S_START], rcx
    mov  byte [rbx + S_ON], 1
    lea  rsi, [rdi + H_KEY]             ; INNER
    mov  rdi, rbx
    mov  rdx, rsp
    mov  ecx, 2
    call .hz_l4_init
    add  rsp, 16
    pop  rbx
    ret

; .hz_sign_take  rdi = H, esi = strand, rdx = p, rcx = n   the bytes into this statement's strand pass
.hz_sign_take:
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov  rbx, rdi
    mov  r12d, esi
    mov  r13, rdx
    mov  r14, rcx
    cmp  byte [rbx + H_ON], 0
    je   .gt_r
    cmp  byte [rbx + H_BAD], 0
    jne  .gt_r
    test r14, r14
    jz   .gt_r
    imul r15, r12, SS_SIZE
    add  r15, [rbx + H_SST]
    cmp  byte [r15 + S_ON], 0
    jne  .gt_f
    mov  rdi, rbx
    mov  rsi, r15
    mov  edx, r12d
    mov  rcx, [rbx + H_VLEN + r12*8]
    call .hz_sstrand_begin
.gt_f:
    mov  rdi, r15
    mov  rsi, r13
    mov  rdx, r14
    call .hz_l4_feed
    add  [rbx + H_VLEN + r12*8], r14
    mov  byte [rbx + H_DIRTY], 1
.gt_r:
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_slot_whole  rdi = record, rsi = its size, rdx = out8
;   an unkeyed mix of the record's other bytes: it tells a record torn by a
;   crash (the last one, cut off) from a whole one that does not match
.hz_slot_whole:
    push rbx
    push r12
    push r13
    sub  rsp, 32
    mov  rbx, rdi
    mov  r12, rsi
    mov  r13, rdx
    mov  rdi, rsp
    call .hz_reset
    mov  rdi, rsp
    mov  rsi, rbx
    lea  rdx, [r12 - 8]
    call .hz_absorb
    mov  rdi, rsp
    mov  rsi, r13
    mov  edx, 8
    call .hz_squeeze
    add  rsp, 32
    pop  r13
    pop  r12
    pop  rbx
    ret

; record: number 8 | k 4 | k x (strand 4, start 8, length 8) | sign 32 | whole 8
%define SW_REC   0                      ; up to 12 + 20*64 + 40 = 1332
%define SW_SD    1344                   ; 32 * 64
%define SW_FRAME 3400
; .hz_seal_write  rdi = H -> eax 0 / -1    the statement's sign, appended
.hz_seal_write:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    sub  rsp, SW_FRAME
    mov  rbx, rdi
    mov  eax, 0
    cmp  byte [rbx + H_ON], 0
    je   .sw_ret
    cmp  byte [rbx + H_BAD], 0
    jne  .sw_ret
    cmp  byte [rbx + H_DIRTY], 0
    je   .sw_ret
    mov  byte [rbx + H_DIRTY], 0
    mov  rax, [rbx + H_STMT]
    inc  rax
    mov  [rsp + SW_REC], rax
    mov  r12d, 0                        ; strand
    mov  r13d, 0                        ; k
.sw_s:
    cmp  r12d, [rbx + H_N]
    jae  .sw_sd
    imul r15, r12, SS_SIZE
    add  r15, [rbx + H_SST]
    cmp  byte [r15 + S_ON], 0
    je   .sw_n
    imul rbp, r13, 20
    lea  rbp, [rsp + SW_REC + 12 + rbp]
    mov  [rbp], r12d
    mov  rax, [r15 + S_START]
    mov  [rbp + 4], rax
    mov  rax, [r15 + L_LEN]
    mov  [rbp + 12], rax
    mov  rdi, r15
    mov  rsi, r13
    shl  rsi, 5
    lea  rsi, [rsp + SW_SD + rsi]
    call .hz_l4_final
    mov  byte [r15 + S_ON], 0
    inc  r13d
.sw_n:
    inc  r12d
    jmp  .sw_s
.sw_sd:
    mov  eax, 0
    test r13d, r13d
    jz   .sw_ret
    mov  [rsp + SW_REC + 8], r13d
    imul r14, r13, 20
    add  r14, 52                        ; record size
    mov  rdi, rbx
    lea  rsi, [rbx + H_PREV]
    lea  rdx, [rsp + SW_REC]
    mov  ecx, r13d
    lea  r8, [rsp + SW_SD]
    lea  r9, [rsp + SW_REC + r14 - 40]
    call .hz_sign_of
    lea  rdi, [rsp + SW_REC]
    mov  rsi, r14
    lea  rdx, [rsp + SW_REC + r14 - 8]
    call .hz_slot_whole
    mov  rdi, rbx
    lea  rsi, [rsp + SW_REC]
    mov  rdx, r14
    mov  rcx, [rbx + H_FLEN]
    call .hz_io_seal_write              ; rdi H, rsi buf, rdx n, rcx offset
    test eax, eax
    jnz  .sw_fail
    add  [rbx + H_FLEN], r14
    inc  qword [rbx + H_STMT]
    lea  rdi, [rbx + H_PREV]
    lea  rsi, [rsp + SW_REC + r14 - 40]
    mov  edx, 32
    call .hz_memcpy
    mov  eax, 0
    jmp  .sw_ret
.sw_fail:
    mov  eax, -1
.sw_ret:
    add  rsp, SW_FRAME
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret

; .hz_signs_check  rdi = H, rsi = f, rdx = fl, rcx = bufs (ptr[n]), r8 = sizes (u64[n]) -> eax 1 / 0
;   every whole record against the strands: H_VLEN = the signed lengths,
;   H_STMT/H_PREV the last record, H_FLEN the bytes of the log in use (a torn
;   last record left out)
%define SC_SD    0                      ; 32 * 64
%define SC_X     2048                   ; sstrand (160)
%define SC_SIGN  2208
%define SC_W     2240
%define SC_F     2248
%define SC_FL    2256
%define SC_BUFS  2264
%define SC_SIZES 2272
%define SC_OFF   2280
%define SC_K     2288
%define SC_SZ    2296
%define SC_LAST  2304
%define SC_OK    2312
%define SC_FRAME 2328
.hz_signs_check:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    sub  rsp, SC_FRAME
    mov  rbx, rdi
    mov  [rsp + SC_F], rsi
    mov  [rsp + SC_FL], rdx
    mov  [rsp + SC_BUFS], rcx
    mov  [rsp + SC_SIZES], r8
    mov  qword [rsp + SC_OK], 0
    mov  r12, rsi                       ; f
    cmp  rdx, SG_HDR
    jb   .gk_ret
    mov  rax, [.hz_magic]
    cmp  [r12], rax
    jne  .gk_ret
    cmp  dword [r12 + 8], 1
    jne  .gk_ret
    mov  eax, [rbx + H_N]
    cmp  [r12 + 12], eax
    jne  .gk_ret
    mov  qword [rsp + SC_OK], 1
    mov  qword [rsp + SC_OFF], SG_HDR
.gk_rec:
    mov  r13, [rsp + SC_OFF]
    mov  rax, [rsp + SC_FL]
    sub  rax, r13                       ; bytes left
    jz   .gk_end
    cmp  rax, 12
    jb   .gk_end                        ; torn
    mov  ecx, [r12 + r13 + 8]
    test ecx, ecx
    jz   .gk_zero
    cmp  ecx, [rbx + H_N]
    ja   .gk_zero
    mov  [rsp + SC_K], rcx
    imul rdx, rcx, 20
    add  rdx, 52
    mov  [rsp + SC_SZ], rdx
    cmp  rax, rdx
    jb   .gk_end                        ; torn
    lea  rdi, [r12 + r13]
    mov  rsi, rdx
    lea  rdx, [rsp + SC_W]
    call .hz_slot_whole
    mov  rdx, [rsp + SC_SZ]
    lea  rcx, [r12 + r13]
    mov  rax, [rsp + SC_W]
    cmp  rax, [rcx + rdx - 8]
    je   .gk_whole
    add  rdx, r13                       ; only the last may be torn
    cmp  rdx, [rsp + SC_FL]
    jae  .gk_end
    jmp  .gk_no
.gk_whole:
    mov  rax, [rbx + H_STMT]
    inc  rax
    cmp  [r12 + r13], rax
    jne  .gk_no
    mov  qword [rsp + SC_LAST], 0
    mov  ebp, 0                         ; entry
.gk_e:
    cmp  rbp, [rsp + SC_K]
    jae  .gk_sign
    imul r14, rbp, 20
    add  r14, r12
    lea  r14, [r14 + r13 + 12]          ; entry
    mov  r15d, [r14]                    ; strand
    cmp  r15d, [rbx + H_N]
    jae  .gk_no
    test ebp, ebp
    jz   .gk_e1
    cmp  r15, [rsp + SC_LAST]
    jbe  .gk_no
.gk_e1:
    mov  [rsp + SC_LAST], r15
    mov  rax, [r14 + 4]                 ; start
    cmp  rax, [rbx + H_VLEN + r15*8]
    jne  .gk_no
    mov  rcx, [r14 + 12]                ; length
    test rcx, rcx
    jz   .gk_no
    add  rax, rcx
    jc   .gk_no
    mov  rdx, [rsp + SC_SIZES]
    cmp  rax, [rdx + r15*8]
    ja   .gk_no
    mov  rdi, rbx
    lea  rsi, [rsp + SC_X]
    mov  edx, r15d
    mov  rcx, [r14 + 4]
    call .hz_sstrand_begin
    mov  rax, [rsp + SC_BUFS]
    mov  rsi, [rax + r15*8]
    add  rsi, [r14 + 4]
    lea  rdi, [rsp + SC_X]
    mov  rdx, [r14 + 12]
    call .hz_l4_feed
    lea  rdi, [rsp + SC_X]
    mov  rsi, rbp
    shl  rsi, 5
    lea  rsi, [rsp + SC_SD + rsi]
    call .hz_l4_final
    inc  ebp
    jmp  .gk_e
.gk_sign:
    mov  rdi, rbx
    lea  rsi, [rbx + H_PREV]
    lea  rdx, [r12 + r13]
    mov  rcx, [rsp + SC_K]
    lea  r8, [rsp + SC_SD]
    lea  r9, [rsp + SC_SIGN]
    call .hz_sign_of
    mov  rdx, [rsp + SC_SZ]
    lea  rsi, [r12 + r13]
    lea  rsi, [rsi + rdx - 40]          ; the stored sign
    mov  ecx, 0
    mov  edx, 0
.gk_cmp:
    mov  al, [rsp + SC_SIGN + rcx]
    xor  al, [rsi + rcx]
    or   dl, al
    inc  ecx
    cmp  ecx, 32
    jb   .gk_cmp
    test dl, dl
    jnz  .gk_no
    mov  ebp, 0
.gk_v:
    cmp  rbp, [rsp + SC_K]
    jae  .gk_next
    imul r14, rbp, 20
    add  r14, r12
    lea  r14, [r14 + r13 + 12]
    mov  r15d, [r14]
    mov  rax, [r14 + 4]
    add  rax, [r14 + 12]
    mov  [rbx + H_VLEN + r15*8], rax
    inc  ebp
    jmp  .gk_v
.gk_next:
    inc  qword [rbx + H_STMT]
    lea  rdi, [rbx + H_PREV]
    lea  rsi, [rsp + SC_SIGN]
    mov  edx, 32
    call .hz_memcpy
    mov  rax, [rsp + SC_SZ]
    add  [rsp + SC_OFF], rax
    jmp  .gk_rec
.gk_zero:                               ; torn into zeros, or altered
    mov  rax, r13
.gk_z:
    cmp  rax, [rsp + SC_FL]
    jae  .gk_end
    cmp  byte [r12 + rax], 0
    jne  .gk_no
    inc  rax
    jmp  .gk_z
.gk_no:
    mov  qword [rsp + SC_OK], 0
.gk_end:
    mov  rax, [rsp + SC_OFF]
    mov  [rbx + H_FLEN], rax
.gk_ret:
    mov  rax, [rsp + SC_OK]
    add  rsp, SC_FRAME
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret

; ════════════════════════════════════════════════════════════════════════════
; SMALL HELPERS
; ════════════════════════════════════════════════════════════════════════════

; .hz_strnlen  rdi = s, rsi = max -> rax
.hz_strnlen:
    mov  rax, 0
    test rdi, rdi
    jz   .sl_d
.sl_l:
    cmp  rax, rsi
    jae  .sl_d
    cmp  byte [rdi + rax], 0
    je   .sl_d
    inc  rax
    jmp  .sl_l
.sl_d:
    ret

; .hz_memcpy  rdi = dst, rsi = src, rdx = n  (returns rdi + n)
.hz_memcpy:
    cmp  rdx, 256
    jae  .mc_rep
.mc_q:
    cmp  rdx, 8
    jb   .mc_b
    mov  rcx, [rsi]
    mov  [rdi], rcx
    add  rsi, 8
    add  rdi, 8
    sub  rdx, 8
    jmp  .mc_q
.mc_b:
    test rdx, rdx
    jz   .mc_d
    mov  cl, [rsi]
    mov  [rdi], cl
    inc  rsi
    inc  rdi
    dec  rdx
    jmp  .mc_b
.mc_rep:
    mov  rcx, rdx
    rep  movsb
.mc_d:
    mov  rax, rdi
    ret

; .hz_key_phi  rdi = NUL-terminated key -> rax = phi, rdx = length   (one pass)
.hz_key_phi:
    mov  rax, 0xcbf29ce484222325
    mov  r8,  0x100000001b3
    mov  rdx, rdi
.kp_l:
    movsx rcx, byte [rdx]
    test rcx, rcx
    jz   .kp_d
    xor  rax, rcx
    imul rax, r8
    rol  rax, 13
    xor  rax, 1618033988
    inc  rdx
    jmp  .kp_l
.kp_d:
    sub  rdx, rdi
    ret

; .hz_phi_tau  rdi = key, rsi = len -> rax   FNV-1a with the phi spiral (signed bytes, as C char)
.hz_phi_tau:
    mov  rax, 0xcbf29ce484222325
    mov  r8,  0x100000001b3
    mov  rcx, 0
.pt_l:
    cmp  rcx, rsi
    jae  .pt_d
    movsx rdx, byte [rdi + rcx]
    xor  rax, rdx                       ; FNV-1a (the hash's own xor)
    imul rax, r8
    rol  rax, 13
    xor  rax, 1618033988                ; (uint64_t)(phi * 1e9)
    inc  rcx
    jmp  .pt_l
.pt_d:
    ret

; .hz_slot  rdi = H, rsi = phi -> rax = &entry (empty or matching)
; Each entry holds the address beside the record pointer, so a probe that
; passes over other rows reads only the table, never their records.
.hz_slot:
    mov  rax, 0x9e3779b97f4a7c15
    imul rax, rsi
    shr  rax, 32
    mov  ecx, [rdi + H_ICAP]
    dec  ecx
    and  eax, ecx                       ; start slot
    mov  r8, [rdi + H_INDEX]
.is_l:
    mov  rdx, rax
    shl  rdx, 4
    cmp  qword [r8 + rdx + 8], 0
    je   .is_hit
    cmp  [r8 + rdx], rsi
    je   .is_hit
    inc  eax
    and  eax, ecx
    jmp  .is_l
.is_hit:
    lea  rax, [r8 + rdx]
    ret

; .hz_find  rdi = H, rsi = phi -> rax = record or 0
.hz_find:
    call .hz_slot
    mov  rax, [rax + 8]
    ret

; .hz_alloc  rdi = H, rsi = n -> rax (16-aligned; from the arena)
.hz_alloc:
    push rbx
    push r12
    mov  rbx, rdi
    lea  r12, [rsi + 15]
    and  r12, -16
.al_try:
    mov  rax, [rbx + H_ACUR]
    lea  rdx, [rax + r12]
    cmp  rdx, [rbx + H_AEND]
    ja   .al_grow
    mov  [rbx + H_ACUR], rdx
    pop  r12
    pop  rbx
    ret
.al_grow:
    mov  rdi, rbx
    mov  rsi, r12
    call .hz_arena_grow                 ; eax 0 ok
    test eax, eax
    jz   .al_try
    mov  eax, 0
    pop  r12
    pop  rbx
    ret

; .hz_index_grow  rdi = H -> eax 0 / -1      double the table at 75%
.hz_index_grow:
    push rbx
    push r12
    push r13
    push r14
    mov  rbx, rdi
    mov  eax, [rbx + H_IUSED]
    imul eax, eax, 100
    mov  ecx, [rbx + H_ICAP]
    imul ecx, ecx, 75
    cmp  eax, ecx
    jb   .ig_ok
    mov  r12, [rbx + H_INDEX]
    mov  r13d, [rbx + H_ICAP]
    lea  esi, [r13d + r13d]
    shl  rsi, 4
    mov  rdi, rbx
    call .hz_table_alloc                ; rax zeroed table
    test rax, rax
    jz   .ig_fail
    mov  [rbx + H_INDEX], rax
    lea  eax, [r13d + r13d]
    mov  [rbx + H_ICAP], eax
    mov  r14d, 0
.ig_l:
    cmp  r14d, r13d
    jae  .ig_free
    mov  rdx, r14
    shl  rdx, 4
    add  rdx, r12
    cmp  qword [rdx + 8], 0
    je   .ig_n
    push rdx
    push rdx
    mov  rdi, rbx
    mov  rsi, [rdx]
    call .hz_slot
    pop  rdx
    pop  rdx
    mov  rcx, [rdx]
    mov  [rax], rcx
    mov  rcx, [rdx + 8]
    mov  [rax + 8], rcx
.ig_n:
    inc  r14d
    jmp  .ig_l
.ig_free:
    mov  rdi, r12
    mov  esi, r13d
    shl  rsi, 4
    call .hz_table_free
.ig_ok:
    mov  eax, 0
    jmp  .ig_ret
.ig_fail:
    mov  eax, -1
.ig_ret:
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_store_bytes  rdi = H, rsi = &ptr field, rdx = &cap field (u32), rcx = src, r8 = n
; copy n bytes + NUL into the record's own buffer, reusing it when it fits
.hz_store_bytes:
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov  rbx, rdi
    mov  r12, rsi
    mov  r13, rdx
    mov  r14, rcx
    mov  r15, r8
    mov  eax, [r13]
    cmp  rax, r15
    ja   .sb_have                       ; cap > n: room for the NUL
    lea  rsi, [r15 + 16]
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .sb_fail
    mov  [r12], rax
    lea  rax, [r15 + 16]
    and  rax, -16
    mov  [r13], eax
.sb_have:
    mov  rdi, [r12]
    mov  rsi, r14
    mov  rdx, r15
    call .hz_memcpy
    mov  byte [rax], 0
    mov  eax, 0
    jmp  .sb_ret
.sb_fail:
    mov  eax, -1
.sb_ret:
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret

; ════════════════════════════════════════════════════════════════════════════
; INDEX APPLY  (one frame's effect on the in-memory lattice)
; ════════════════════════════════════════════════════════════════════════════
; .hz_apply  rdi = H, rsi = frame-info block:
;   +0 phi, +8 key ptr (0 = none), +16 klen, +24 json, +32 jlen, +40 ts,
;   +48 authority (double), +56 tomb (u8), +57 tlen, +58 rlen, +59 strand,
;   +60 ema_on_existing (u8), +64 type ptr, +72 ref ptr
; -> eax 0 / -1
.hz_apply:
    push rbx
    push r12
    push r13
    mov  rbx, rdi
    mov  r12, rsi
    mov  rdi, rbx
    call .hz_index_grow
    test eax, eax
    jnz  .ap_fail
    mov  rdi, rbx
    mov  rsi, [r12]
    call .hz_slot
    mov  r13, [rax + 8]
    test r13, r13
    jnz  .ap_have
    push rax
    push rax
    mov  rdi, rbx
    mov  esi, R_SIZE
    call .hz_alloc
    mov  r13, rax
    pop  rdx
    pop  rdx
    test r13, r13
    jz   .ap_fail
    mov  rdi, r13
    mov  ecx, R_SIZE/8
    mov  rax, 0
    rep  stosq
    mov  rax, [r12]
    mov  [r13 + R_PHI], rax
    mov  al, [r12 + 59]
    mov  [r13 + R_STR], al
    mov  byte [r13 + R_DEL], 1
    mov  rcx, [r12]
    mov  [rdx], rcx
    mov  [rdx + 8], r13
    inc  dword [rbx + H_IUSED]
    jmp  .ap_fill
.ap_have:
    movzx eax, byte [r13 + R_TLEN]      ; a record that changes its type: snapshots start over
    test eax, eax
    jz   .ap_tsame
    cmp  al, [r12 + 57]
    jne  .ap_tmove
    mov  rsi, [r12 + 64]
    lea  rdi, [r13 + R_TYPE]
    mov  ecx, eax
    repe cmpsb
    je   .ap_tsame
.ap_tmove:
    inc  qword [rbx + H_TMOVE]
.ap_tsame:
    cmp  byte [r12 + 60], 0
    je   .ap_fill
    movsd xmm0, [r13 + R_AUTH]          ; boot: EMA on a record seen before
    mulsd xmm0, [.hz_beta]
    movsd xmm1, [.hz_alpha]
    addsd xmm1, xmm0
    movsd [r12 + 48], xmm1
.ap_fill:
    mov  al, [r12 + 56]
    mov  [r13 + R_DEL], al
    mov  rcx, [r12 + 8]
    test rcx, rcx
    jz   .ap_nokey
    mov  rdi, rbx
    lea  rsi, [r13 + R_KEY]
    lea  rdx, [r13 + R_KCAP]
    mov  r8, [r12 + 16]
    call .hz_store_bytes
    test eax, eax
    jnz  .ap_fail
    mov  eax, [r12 + 16]
    mov  [r13 + R_KLEN], eax
.ap_nokey:
    mov  rdi, rbx
    lea  rsi, [r13 + R_JSON]
    lea  rdx, [r13 + R_JCAP]
    mov  rcx, [r12 + 24]
    mov  r8, [r12 + 32]
    call .hz_store_bytes
    test eax, eax
    jnz  .ap_fail
    mov  eax, [r12 + 32]
    mov  [r13 + R_JLEN], eax
    lea  rdi, [r13 + R_TYPE]            ; type and ref, zero-filled
    mov  ecx, 49
    mov  al, 0
    rep  stosb
    movzx edx, byte [r12 + 57]
    mov  [r13 + R_TLEN], dl
    lea  rdi, [r13 + R_TYPE]
    mov  rsi, [r12 + 64]
    call .hz_memcpy
    movzx edx, byte [r12 + 58]
    mov  [r13 + R_RLEN], dl
    lea  rdi, [r13 + R_REF]
    mov  rsi, [r12 + 72]
    call .hz_memcpy
    mov  rax, [r12 + 48]
    mov  [r13 + R_AUTH], rax
    mov  rax, [r12 + 40]
    mov  [r13 + R_TS], rax
    mov  rcx, [rbx + H_LOG]             ; the change log, when a snapshot reads it
    test rcx, rcx
    jz   .ap_nolog
    mov  rax, [rbx + H_MUT]
    and  eax, LOGCAP - 1
    mov  [rcx + rax*8], r13
.ap_nolog:
    inc  qword [rbx + H_MUT]
    mov  eax, 0
    jmp  .ap_ret
.ap_fail:
    mov  eax, -1
.ap_ret:
    pop  r13
    pop  r12
    pop  rbx
    ret

; ════════════════════════════════════════════════════════════════════════════
; LOAD FRAMES  (v4 compact frames and the older signed frames)
; ════════════════════════════════════════════════════════════════════════════
; .hz_load_strand  rdi = H, esi = strand, rdx = buf, rcx = len
.hz_load_strand:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    sub  rsp, 88                        ; frame-info block
    mov  rbx, rdi
    mov  r15d, esi
    mov  r12, rdx                       ; cursor
    lea  r13, [rdx + rcx]               ; end
.ls_next:
    cmp  r12, r13
    jae  .ls_done
    mov  rax, r13
    sub  rax, r12
    cmp  byte [r12], SF_VER
    jne  .ls_old
    cmp  rax, 26
    jb   .ls_done
    mov  cl,  [r12 + 1]                 ; type
    mov  edx, [r12 + 14]                ; payload length
    mov  r8d, [r12 + 2]                 ; authority
    mov  r9d, [r12 + 6]                 ; addr lo
    mov  r10d,[r12 + 10]                ; addr hi
    mov  r11, [r12 + 18]                ; timestamp
    mov  r14d, 26
    jmp  .ls_hdr
.ls_old:
    cmp  rax, 62
    jb   .ls_done
    mov  cl, 0
    cmp  byte [r12], 1
    jne  .ls_oldt
    mov  cl,  [r12 + 1]
.ls_oldt:
    mov  edx, [r12 + 18]
    mov  r8d, [r12 + 6]
    mov  r9d, [r12 + 10]
    mov  r10d,[r12 + 14]
    mov  r11, [r12 + 22]
    mov  r14d, 62
.ls_hdr:
    cmp  edx, MAXPAY
    ja   .ls_done
    sub  rax, r14
    cmp  rax, rdx
    jb   .ls_done                       ; a torn tail
    lea  rbp, [r12 + r14]               ; payload
    lea  r12, [rbp + rdx]               ; next frame
    cmp  cl, FRAME_STORE
    jne  .ls_next_chk
    test edx, edx
    jz   .ls_next_chk
    ; header fields into the block
    shl  r10, 32
    or   r9, r10
    mov  [rsp], r9                      ; phi
    mov  [rsp + 40], r11                ; ts
    cvtsi2sd xmm0, r8                   ; authority = fp / 256
    mulsd xmm0, [.hz_inv256]
    movsd [rsp + 48], xmm0
    mov  byte [rsp + 60], 1             ; EMA on records seen before
    mov  [rsp + 59], r15b
    ; payload [flags|type][type][ref_len][ref][key_len:2][key][json]
    lea  r10, [rbp + rdx]               ; payload end
    movzx eax, byte [rbp]
    mov  ecx, eax
    and  ecx, 0x1F
    mov  [rsp + 57], cl
    mov  r9d, eax
    shr  r9d, 6
    and  r9d, 1
    mov  [rsp + 56], r9b                ; tomb
    lea  rsi, [rbp + 1]
    mov  [rsp + 64], rsi                ; type
    add  rsi, rcx
    cmp  rsi, r10
    jae  .ls_next_chk
    movzx ecx, byte [rsi]
    cmp  ecx, 16
    ja   .ls_next_chk
    inc  rsi
    mov  [rsp + 58], cl
    mov  [rsp + 72], rsi                ; ref
    add  rsi, rcx
    cmp  rsi, r10
    ja   .ls_next_chk
    mov  qword [rsp + 8], 0
    test al, 0x80
    jz   .ls_json
    lea  rcx, [rsi + 2]
    cmp  rcx, r10
    ja   .ls_next_chk
    movzx ecx, word [rsi]
    add  rsi, 2
    lea  rax, [rsi + rcx]
    cmp  rax, r10
    ja   .ls_next_chk
    mov  [rsp + 8], rsi
    mov  [rsp + 16], rcx
    add  rsi, rcx
.ls_json:
    mov  [rsp + 24], rsi
    mov  rax, r10
    sub  rax, rsi
    mov  [rsp + 32], rax
    mov  rdi, rbx
    mov  rsi, rsp
    call .hz_apply
.ls_next_chk:
    cmp  r12, r13
    jb   .ls_next
.ls_done:
    add  rsp, 88
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret

; ════════════════════════════════════════════════════════════════════════════
; WRITING  (strand buffers, statements, their signs)
; ════════════════════════════════════════════════════════════════════════════

; .hz_wb_flush  rdi = H, esi = strand -> eax    write the buffer, take it into the statement's sign
.hz_wb_flush:
    push rbx
    push r12
    push r13
    mov  rbx, rdi
    mov  r12d, esi
    imul r13, r12, 24
    lea  r13, [rbx + H_WB + r13]
    mov  eax, 0
    cmp  qword [r13 + 8], 0
    je   .wf_ret
    mov  rdi, rbx
    mov  esi, r12d
    mov  rdx, [r13]
    mov  rcx, [r13 + 8]
    call .hz_sign_take
.wf_write:
    mov  rdi, rbx
    mov  esi, r12d
    mov  rdx, [r13]
    mov  rcx, [r13 + 8]
    call .hz_io_append                  ; eax 0 / -1, H_LEN += n
    mov  qword [r13 + 8], 0
.wf_ret:
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_flush_all  rdi = H -> eax      every strand, then the statement's sign
.hz_flush_all:
    push rbx
    push r12
    push r13
    mov  rbx, rdi
    mov  r13d, 0                        ; result
    mov  r12d, 0
.fa_l:
    cmp  r12d, [rbx + H_N]
    jae  .fa_seal
    mov  rdi, rbx
    mov  esi, r12d
    call .hz_wb_flush
    or   r13d, eax
    inc  r12d
    jmp  .fa_l
.fa_seal:
    mov  rdi, rbx
    call .hz_seal_write
    or   eax, r13d
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_wb_reserve  rdi = H, esi = strand, rdx = need -> rax = where the frame goes (0 = fail)
.hz_wb_reserve:
    push rbx
    push r12
    push r13
    push r14
    mov  rbx, rdi
    mov  r12d, esi
    mov  r14, rdx
    imul r13, r12, 24
    lea  r13, [rbx + H_WB + r13]
    mov  rax, [r13 + 8]
    add  rax, r14
    cmp  rax, [r13 + 16]
    jbe  .wr_fit
    cmp  qword [r13 + 8], 0             ; a full buffer is written early, unsigned
    je   .wr_big
    mov  rdi, rbx
    mov  esi, r12d
    call .hz_wb_flush
    test eax, eax
    jnz  .wr_fail
    cmp  r14, [r13 + 16]
    jbe  .wr_fit
.wr_big:
    lea  rsi, [r14 + WBUF_MAX]          ; a frame bigger than the buffer: a bigger one
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .wr_fail
    mov  [r13], rax
    lea  rax, [r14 + WBUF_MAX]
    mov  [r13 + 16], rax
.wr_fit:
    mov  rax, [r13]
    add  rax, [r13 + 8]
    add  [r13 + 8], r14
    jmp  .wr_ret
.wr_fail:
    mov  eax, 0
.wr_ret:
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_put_frame  rdi = H, rsi = key, rdx = type, rcx = ref, r8 = json, r9 = jlen,
;                [rsp+8] = tomb  -> eax 0 / -1 / -4 / -5
.hz_put_frame:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    sub  rsp, 152                       ; +0..87 frame-info, +88 locals
    mov  rbx, rdi
    mov  [rsp + 88], rsi                ; key
    mov  [rsp + 96], rdx                ; type
    mov  [rsp + 104], rcx               ; ref
    mov  [rsp + 24], r8                 ; json
    mov  [rsp + 32], r9                 ; jlen
    mov  rax, [rsp + 152 + 56]          ; tomb argument
    mov  [rsp + 56], al
    mov  eax, ERR
    test rsi, rsi
    jz   .pf_ret
    mov  eax, ERR_SEAL
    cmp  byte [rbx + H_BAD], 0
    jne  .pf_ret
    mov  rdi, rsi                       ; phi = phi_tau(key, strlen(key)), one pass
    call .hz_key_phi
    mov  [rsp + 112], rdx               ; full key length
    mov  [rsp], rax
    mov  r15, rax
    mov  ecx, [rbx + H_N]
    dec  ecx
    and  ecx, eax
    mov  r14d, ecx                      ; strand
    mov  [rsp + 59], cl
    mov  rdi, rbx
    mov  rsi, r15
    call .hz_find
    mov  r13, rax                       ; existing (may be a tombstone)
    ; new authority: 1 on the first sight, else alpha + (1 - alpha) * previous
    movsd xmm0, [.hz_one]
    test r13, r13
    jz   .pf_w
    movsd xmm1, [r13 + R_AUTH]
    ucomisd xmm1, [.hz_milli]
    jb   .pf_w
    mulsd xmm1, [.hz_beta]
    movsd xmm0, [.hz_alpha]
    addsd xmm0, xmm1
.pf_w:
    movsd [rsp + 48], xmm0
    cmp  byte [rsp + 56], 0
    je   .pf_types
    mov  eax, ERR_NOTFND                ; a delete needs a live row
    test r13, r13
    jz   .pf_ret
    cmp  byte [r13 + R_DEL], 0
    jne  .pf_ret
    lea  rax, [r13 + R_TYPE]
    mov  [rsp + 96], rax
    lea  rax, [r13 + R_REF]
    mov  [rsp + 104], rax
.pf_types:
    mov  rdi, [rsp + 96]
    mov  esi, 31
    call .hz_strnlen
    mov  [rsp + 57], al
    mov  rdi, [rsp + 104]
    mov  esi, 16
    call .hz_strnlen
    mov  [rsp + 58], al
    mov  rax, [rsp + 112]
    cmp  rax, 1024
    jbe  .pf_kl
    mov  eax, 1024
.pf_kl:
    mov  [rsp + 16], rax                ; key length in the frame
    ; enc = 1 + tlen + 1 + rlen + 2 + klen + jlen
    movzx eax, byte [rsp + 57]
    movzx ecx, byte [rsp + 58]
    lea  rbp, [rax + rcx + 4]
    add  rbp, [rsp + 16]
    add  rbp, [rsp + 32]                ; enc length
    lea  rdx, [rbp + 26]
    mov  rdi, rbx
    mov  esi, r14d
    call .hz_wb_reserve
    test rax, rax
    jz   .pf_err
    mov  r12, rax
    ; header: version, type, authority fp, addr lo, addr hi, payload len, ts
    mov  byte [r12], SF_VER
    mov  byte [r12 + 1], FRAME_STORE
    movsd xmm0, [rsp + 48]
    mulsd xmm0, [.hz_256]
    cvttsd2si rax, xmm0
    mov  [r12 + 2], eax
    mov  [r12 + 6], r15                 ; addr lo, addr hi
    mov  [r12 + 14], ebp
    cmp  dword [rbx + H_BATCH], 0       ; one time for a whole statement
    je   .pf_now
    mov  rax, [rbx + H_TS]
    test rax, rax
    jnz  .pf_ts
    call .hz_now_ms
    mov  [rbx + H_TS], rax
    jmp  .pf_ts
.pf_now:
    call .hz_now_ms
.pf_ts:
    mov  [r12 + 18], rax
    mov  [rsp + 40], rax
    ; payload
    lea  rdi, [r12 + 26]
    movzx eax, byte [rsp + 57]
    mov  edx, eax
    or   al, 0x80
    cmp  byte [rsp + 56], 0
    je   .pf_f
    or   al, 0x40
.pf_f:
    mov  [rdi], al
    inc  rdi
    mov  rsi, [rsp + 96]
    call .hz_memcpy
    mov  rdi, rax
    movzx edx, byte [rsp + 58]
    mov  [rdi], dl
    inc  rdi
    mov  rsi, [rsp + 104]
    call .hz_memcpy
    mov  rdi, rax
    mov  rdx, [rsp + 16]
    mov  [rdi], dx
    add  rdi, 2
    mov  [rsp + 8], rdi                 ; the key, as written, for the record
    mov  rsi, [rsp + 88]
    call .hz_memcpy
    mov  rdi, rax
    mov  rsi, [rsp + 24]
    mov  rdx, [rsp + 32]
    call .hz_memcpy
    ; the record, before an automatic flush could move the buffer
    mov  rax, [rsp + 96]                ; type/ref bytes: copy out (they may be the record's own)
    mov  [rsp + 64], rax
    mov  rax, [rsp + 104]
    mov  [rsp + 72], rax
    lea  rax, [r12 + 26 + 1]
    mov  [rsp + 64], rax                ; type as written in the frame
    movzx ecx, byte [rsp + 57]
    lea  rax, [rax + rcx + 1]
    mov  [rsp + 72], rax                ; ref as written in the frame
    mov  rax, [rsp + 112]
    mov  [rsp + 16], rax                ; record keeps the whole key
    mov  rax, [rsp + 88]
    mov  [rsp + 8], rax
    mov  byte [rsp + 60], 0
    mov  rdi, rbx
    mov  rsi, rsp
    call .hz_apply
    test eax, eax
    jnz  .pf_err
    cmp  dword [rbx + H_BATCH], 0       ; outside a statement every put is one
    jne  .pf_ok
    mov  rdi, rbx
    call .hz_flush_all
    test eax, eax
    jnz  .pf_err
.pf_ok:
    mov  eax, 0
    jmp  .pf_ret
.pf_err:
    mov  eax, ERR
.pf_ret:
    add  rsp, 152
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret

; ════════════════════════════════════════════════════════════════════════════
; BOOT  (check every statement's sign, load the lattice)
; ════════════════════════════════════════════════════════════════════════════
;   signs match          cut off any unsigned tail (an unfinished statement), load
;   no signed statement  strands empty: a new store; strands holding new frames
;                        while signs.hdgl was begun: the first statement did not
;                        finish, cut off; anything else: refused (a store from
;                        before the signs: open it once with the C build, which
;                        checks the old seal or signatures and signs it)
;   no match             load nothing, refuse writes

%define BT_SIZE   512                   ; u64[64] strand bytes
%define BT_MAP    1024                  ; u64[64] bytes mapped
%define BT_END    1536                  ; u64[64] most bytes any record names (metal reads this much)
%define BT_F      2048                  ; signs.hdgl
%define BT_FL     2056
%define BT_HDR    2064                  ; 16
%define BT_FRAME  2088
; .hz_boot  rdi = H -> eax 0 / -1
.hz_boot:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    sub  rsp, BT_FRAME
    mov  rbx, rdi
    mov  rdi, rsp
    mov  ecx, BT_FRAME / 8
    mov  rax, 0
    rep  stosq
    mov  qword [rbx + H_STMT], 0
    mov  qword [rbx + H_FLEN], 0
    lea  rdi, [rbx + H_PREV]
    mov  ecx, 4
    rep  stosq
    lea  rdi, [rbx + H_VLEN]
    mov  ecx, 64
    rep  stosq
    cmp  byte [rbx + H_ON], 0
    je   .bt_strands
    mov  rdi, rbx
    call .hz_keys
    mov  esi, [rbx + H_N]
    imul esi, esi, SS_SIZE
    mov  r12, rsi
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .bt_err
    mov  [rbx + H_SST], rax
    mov  rdi, rax
    mov  rcx, r12
    mov  eax, 0
    rep  stosb
    mov  rdi, rbx
    lea  rsi, [rsp + BT_FL]
    call .hz_io_signs_load
    mov  [rsp + BT_F], rax
    ; the most bytes each strand's records name (metal reads no more)
    mov  r12, rax
    mov  r13, SG_HDR
    cmp  qword [rsp + BT_FL], SG_HDR
    jb   .bt_strands
.bt_pw:
    mov  rax, [rsp + BT_FL]
    sub  rax, r13
    cmp  rax, 12
    jb   .bt_strands
    mov  ecx, [r12 + r13 + 8]
    test ecx, ecx
    jz   .bt_strands
    cmp  ecx, [rbx + H_N]
    ja   .bt_strands
    imul r14, rcx, 20
    add  r14, 52
    cmp  rax, r14
    jb   .bt_strands
    mov  ebp, 0
.bt_pe:
    cmp  ebp, ecx
    jae  .bt_pn
    imul rdx, rbp, 20
    add  rdx, r12
    lea  rdx, [rdx + r13 + 12]
    mov  r15d, [rdx]
    cmp  r15d, [rbx + H_N]
    jae  .bt_pc
    mov  rax, [rdx + 4]
    add  rax, [rdx + 12]
    cmp  rax, [rsp + BT_END + r15*8]
    jbe  .bt_pc
    mov  [rsp + BT_END + r15*8], rax
.bt_pc:
    inc  ebp
    jmp  .bt_pe
.bt_pn:
    add  r13, r14
    jmp  .bt_pw
.bt_strands:
    mov  ebp, 0
.bt_rd:
    cmp  ebp, [rbx + H_N]
    jae  .bt_check
    mov  rdi, rbx
    mov  esi, ebp
    mov  rdx, [rsp + BT_END + rbp*8]
    lea  rcx, [rsp + BT_SIZE + rbp*8]
    call .hz_io_load                    ; rax = buffer, size at [rcx]
    mov  [rsp + rbp*8], rax
    mov  rcx, [rsp + BT_SIZE + rbp*8]
    mov  [rsp + BT_MAP + rbp*8], rcx
    inc  ebp
    jmp  .bt_rd
.bt_check:
    cmp  byte [rbx + H_ON], 0
    je   .bt_load
    cmp  qword [rsp + BT_FL], SG_HDR
    jb   .bt_nosign
    mov  rdi, rbx
    mov  rsi, [rsp + BT_F]
    mov  rdx, [rsp + BT_FL]
    lea  rcx, [rsp]
    lea  r8, [rsp + BT_SIZE]
    call .hz_signs_check
    test eax, eax
    jz   .bt_bad
    cmp  qword [rbx + H_STMT], 0
    je   .bt_nosign
    mov  ebp, 0
.bt_vl:
    cmp  ebp, [rbx + H_N]
    jae  .bt_log
    mov  rax, [rbx + H_VLEN + rbp*8]
    mov  [rsp + BT_SIZE + rbp*8], rax   ; the signed length becomes the length
    inc  ebp
    jmp  .bt_vl
.bt_nosign:
    ; no signed statement: strands empty, or the first statement unfinished
    mov  ebp, 0
.bt_ns:
    cmp  ebp, [rbx + H_N]
    jae  .bt_log
    cmp  qword [rsp + BT_SIZE + rbp*8], 0
    je   .bt_nsn
    cmp  qword [rsp + BT_FL], SG_HDR
    jb   .bt_bad                        ; frames and no sign log: refused
    mov  rax, [rsp + rbp*8]
    test rax, rax
    jz   .bt_bad
    cmp  byte [rax], SF_VER
    jne  .bt_bad                        ; frames from before the signs
    mov  qword [rsp + BT_SIZE + rbp*8], 0
.bt_nsn:
    inc  ebp
    jmp  .bt_ns
.bt_log:
    mov  rax, [rbx + H_FLEN]
    cmp  [rsp + BT_FL], rax
    jbe  .bt_hdr
    mov  rdi, rbx
    mov  rsi, rax
    call .hz_io_signs_cut               ; a torn record
.bt_hdr:
    cmp  qword [rbx + H_FLEN], SG_HDR
    jae  .bt_cut
    mov  rax, [.hz_magic]
    mov  [rsp + BT_HDR], rax
    mov  dword [rsp + BT_HDR + 8], 1
    mov  eax, [rbx + H_N]
    mov  [rsp + BT_HDR + 12], eax
    mov  rdi, rbx
    lea  rsi, [rsp + BT_HDR]
    mov  edx, SG_HDR
    mov  ecx, 0
    call .hz_io_seal_write
    test eax, eax
    jnz  .bt_err
    mov  qword [rbx + H_FLEN], SG_HDR
.bt_cut:
    mov  ebp, 0
.bt_ct:
    cmp  ebp, [rbx + H_N]
    jae  .bt_load
    mov  rdi, rbx
    mov  esi, ebp
    mov  rdx, [rsp + BT_SIZE + rbp*8]
    call .hz_io_truncate
    inc  ebp
    jmp  .bt_ct
.bt_load:
    mov  ebp, 0
.bt_ld:
    cmp  ebp, [rbx + H_N]
    jae  .bt_loaded
    mov  rax, [rsp + BT_SIZE + rbp*8]
    mov  [rbx + H_LEN + rbp*8], rax
    mov  rdi, rbx
    mov  esi, ebp
    mov  rdx, [rsp + rbp*8]
    mov  rcx, rax
    test rdx, rdx
    jz   .bt_ldn
    test rcx, rcx
    jz   .bt_ldn
    call .hz_load_strand
.bt_ldn:
    inc  ebp
    jmp  .bt_ld
.bt_loaded:
    mov  byte [rbx + H_DIRTY], 0
    mov  r12d, 0
    jmp  .bt_free
.bt_bad:
    mov  byte [rbx + H_BAD], 1
    mov  r12d, 0
    jmp  .bt_free
.bt_err:
    mov  r12d, -1
.bt_free:
    mov  ebp, 0
.bt_fr:
    cmp  ebp, [rbx + H_N]
    jae  .bt_ffr
    mov  rdi, rbx
    mov  rsi, [rsp + rbp*8]
    mov  rdx, [rsp + BT_MAP + rbp*8]
    call .hz_io_unload
    inc  ebp
    jmp  .bt_fr
.bt_ffr:
    mov  rdi, rbx
    mov  rsi, [rsp + BT_F]
    mov  rdx, [rsp + BT_FL]
    call .hz_io_unload
    mov  eax, r12d
    add  rsp, BT_FRAME
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret
; ════════════════════════════════════════════════════════════════════════════
; THE API  (hosted: System V entry points; metal: the same, called from the shell)
; ════════════════════════════════════════════════════════════════════════════

; .hz_put  rdi = H, rsi = key, rdx = type, rcx = ref, r8 = json, r9 = jlen
.hz_put:
    push 0                              ; tomb = 0
    push 0
    call .hz_put_frame
    add  rsp, 16
    ret

; .hz_del  rdi = H, rsi = key
.hz_del:
    mov  rdx, 0
    mov  rcx, 0
    lea  r8, [.hz_magic + 8]            ; any address: no bytes
    mov  r9, 0
    push 1                              ; tomb
    push 1
    call .hz_put_frame
    add  rsp, 16
    ret

; .hz_get  rdi = H, rsi = key, rdx = &json, rcx = &jlen -> eax 1 live row / 0
.hz_get:
    push rbx
    push r12
    push r13
    mov  rbx, rdi
    mov  r12, rdx
    mov  r13, rcx
    mov  rdi, rsi
    call .hz_key_phi
    mov  rdi, rbx
    mov  rsi, rax
    call .hz_find
    test rax, rax
    jz   .g_no
    cmp  byte [rax + R_DEL], 0
    jne  .g_no
    mov  rcx, [rax + R_JSON]
    mov  [r12], rcx
    mov  ecx, [rax + R_JLEN]
    mov  [r13], rcx
    mov  eax, 1
    jmp  .g_ret
.g_no:
    mov  eax, 0
.g_ret:
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_begin / .hz_end / .hz_flush   statements
.hz_begin:
    cmp  dword [rdi + H_BATCH], 0
    jne  .bg_in
    mov  qword [rdi + H_TS], 0          ; a new statement takes its time at its first frame
.bg_in:
    inc  dword [rdi + H_BATCH]
    ret
.hz_end:
    mov  eax, -1
    cmp  dword [rdi + H_BATCH], 0
    je   .e_r
    dec  dword [rdi + H_BATCH]
    mov  eax, 0
    jnz  .e_r
    jmp  .hz_flush_all
.e_r:
    ret
.hz_flush:
    jmp  .hz_flush_all

; .hz_state  rdi = H -> eax 1 signed and matching, 0 no secret, -1 refused
.hz_state:
    mov  eax, 0
    cmp  byte [rdi + H_ON], 0
    je   .st_r
    mov  eax, 1
    cmp  byte [rdi + H_BAD], 0
    je   .st_r
    mov  eax, -1
.st_r:
    ret

; .hz_live  rdi = H -> rax  live rows
.hz_live:
    mov  rax, 0
    mov  ecx, 0
    mov  rdx, [rdi + H_INDEX]
.lv_l:
    cmp  ecx, [rdi + H_ICAP]
    jae  .lv_d
    mov  r8, rcx
    shl  r8, 4
    mov  r8, [rdx + r8 + 8]
    inc  ecx
    test r8, r8
    jz   .lv_l
    cmp  byte [r8 + R_DEL], 0
    jne  .lv_l
    inc  rax
    jmp  .lv_l
.lv_d:
    ret

; .hz_each  rdi = H, rsi = type (0 = all), rdx = cb(record, user), rcx = user
;   calls cb for every live row (of that type), in index order
.hz_each:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    sub  rsp, 8
    mov  rbx, rdi
    mov  r12, rsi
    mov  r13, rdx
    mov  r14, rcx
    mov  ebp, 0
.ea_l:
    cmp  ebp, [rbx + H_ICAP]
    jae  .ea_d
    mov  rax, [rbx + H_INDEX]
    mov  r15, rbp
    shl  r15, 4
    mov  r15, [rax + r15 + 8]
    inc  ebp
    test r15, r15
    jz   .ea_l
    cmp  byte [r15 + R_DEL], 0
    jne  .ea_l
    test r12, r12
    jz   .ea_cb
    lea  rsi, [r15 + R_TYPE]            ; compare types (both NUL-padded, max 31)
    mov  ecx, 0
.ea_tc:
    mov  al, [r12 + rcx]
    cmp  al, [rsi + rcx]
    jne  .ea_l
    test al, al
    jz   .ea_cb
    inc  ecx
    cmp  ecx, 32
    jb   .ea_tc
.ea_cb:
    mov  rdi, r15
    mov  rsi, r14
    call r13
    jmp  .ea_l
.ea_d:
    add  rsp, 8
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret

; .hz_init  rdi = H (zeroed, H_N, H_SECRET, H_SLEN, H_DIR set) -> eax 0 / -1
.hz_init:
    push rbx
    push r12
    mov  rbx, rdi
    mov  dword [rbx + H_ICAP], 4096
    mov  esi, 4096*16
    call .hz_table_alloc
    test rax, rax
    jz   .in_fail
    mov  [rbx + H_INDEX], rax
    mov  r12d, 0                        ; strand write buffers
.in_wb:
    cmp  r12d, [rbx + H_N]
    jae  .in_open
    mov  rdi, rbx
    mov  esi, WBUF_MAX
    call .hz_alloc
    test rax, rax
    jz   .in_fail
    imul rcx, r12, 24
    mov  [rbx + H_WB + rcx], rax
    mov  qword [rbx + H_WB + rcx + 16], WBUF_MAX
    inc  r12d
    jmp  .in_wb
.in_open:
    mov  byte [rbx + H_ON], 0
    cmp  qword [rbx + H_SLEN], 0
    je   .in_io
    mov  byte [rbx + H_ON], 1
.in_io:
    mov  rdi, rbx
    call .hz_io_open                    ; strands + seal
    test eax, eax
    jnz  .in_fail
    mov  rdi, rbx
    call .hz_boot
    pop  r12
    pop  rbx
    ret
.in_fail:
    mov  eax, -1
    pop  r12
    pop  rbx
    ret

%include "hdgl_sql.asm"

%ifdef HZ_METAL
; ════════════════════════════════════════════════════════════════════════════
; METAL I/O  (hdgl_router64: no OS, no libc; strands live in disk sectors)
; ════════════════════════════════════════════════════════════════════════════
; Disk layout (512-byte sectors, LBA28 on the boot disk's ATA channel):
;   HZ_LBA            the sign log's length ('HDGLSLOG', u64)
;   HZ_LBA + 8 + s*HZ_SPS   strand s, HZ_SPS sectors (4 MiB) each
;   HZ_SLOG           signs.hdgl, 4 MiB
; A strand's length is the length its signs name: bytes past it are an
; unfinished statement and are written over by the next one.
; Memory: the store's state at HZ_MEM, its arena up to HZ_MEM_END.
%define HZ_LBA      4096
%define HZ_SPS      8192
%define HZ_SLOG     (HZ_LBA + 8 + 8 * HZ_SPS)   ; the sign log, after the 8 strands
%define HZ_SLOG_MAX (8192 * 512)                ; 4 MiB
%define HZ_MEM      0x1000000
%define HZ_ARENA    0x1010000
%define HZ_MEM_END  0x3E00000
%define HZ_BOUNCE   0x100E000            ; one sector (below the store, above the router's 0x10A000)

; .hz_table_alloc  rdi = H, rsi = bytes -> rax, zeroed (from the arena)
.hz_table_alloc:
    push rsi
    push rsi
    call .hz_alloc
    pop  rcx
    pop  rcx
    test rax, rax
    jz   .mt_r
    push rax
    mov  rdi, rax
    mov  eax, 0
    rep  stosb
    pop  rax
.mt_r:
    ret
.hz_table_free:                         ; the arena is let go of all at once
    ret
.hz_arena_grow:                         ; a fixed arena: full is full
    mov  eax, -1
    ret
.hz_io_unload:
    ret
.hz_io_truncate:                        ; the length is the signs'
    ret

; .hz_rtc_bcd  al = CMOS register -> eax binary
.hz_rtc_reg:
    out  0x70, al
    in   al, 0x71
    movzx eax, al
    mov  ecx, eax                       ; BCD -> binary
    shr  ecx, 4
    and  eax, 0x0F
    imul ecx, ecx, 10
    add  eax, ecx
    ret

; .hz_now_ms -> rax   the CMOS clock as milliseconds since 1970 (second steps)
.hz_now_ms:
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
.nm_wait:
    mov  al, 0x0A                       ; wait out an update in progress
    out  0x70, al
    in   al, 0x71
    test al, 0x80
    jnz  .nm_wait
    mov  al, 0x09
    call .hz_rtc_reg
    lea  r8d, [eax + 2000]              ; year
    mov  al, 0x08
    call .hz_rtc_reg
    mov  esi, eax                       ; month
    mov  al, 0x07
    call .hz_rtc_reg
    mov  edi, eax                       ; day
    ; days from civil (Howard Hinnant): y -= m <= 2; era = y / 400 ...
    mov  eax, r8d
    cmp  esi, 2
    ja   .nm_y
    dec  eax
.nm_y:
    mov  r8d, eax                       ; y (>= 2000, so era = y / 400 stays positive)
    mov  edx, 0
    mov  ecx, 400
    div  ecx                            ; eax = era, edx = yoe
    mov  ebx, eax
    mov  ecx, edx                       ; yoe
    mov  eax, esi                       ; doy = (153*(m + (m > 2 ? -3 : 9)) + 2)/5 + d - 1
    cmp  esi, 2
    ja   .nm_m3
    add  eax, 9
    jmp  .nm_m
.nm_m3:
    sub  eax, 3
.nm_m:
    imul eax, eax, 153
    add  eax, 2
    mov  edx, 0
    push rcx
    mov  ecx, 5
    div  ecx
    pop  rcx
    add  eax, edi
    dec  eax                            ; doy
    mov  esi, eax
    mov  eax, ecx                       ; doe = yoe*365 + yoe/4 - yoe/100 + doy
    imul eax, eax, 365
    mov  edx, ecx
    shr  edx, 2
    add  eax, edx
    push rax
    mov  eax, ecx
    mov  edx, 0
    mov  ecx, 100
    div  ecx
    mov  edx, eax
    pop  rax
    sub  eax, edx
    add  eax, esi                       ; doe
    imul rbx, rbx, 146097
    add  rbx, rax
    sub  rbx, 719468                    ; days since 1970-01-01
    imul rbx, rbx, 86400
    mov  al, 0x04
    call .hz_rtc_reg
    imul eax, eax, 3600
    add  rbx, rax
    mov  al, 0x02
    call .hz_rtc_reg
    imul eax, eax, 60
    add  rbx, rax
    mov  al, 0x00
    call .hz_rtc_reg
    add  rbx, rax
    imul rax, rbx, 1000
    pop  r8
    pop  rdi
    pop  rsi
    pop  rdx
    pop  rcx
    pop  rbx
    ret

; .hz_sec_read  eax = LBA -> the sector at HZ_BOUNCE
.hz_sec_read:
    push rcx
    push rdi
    mov  cl, 1
    mov  rdi, HZ_BOUNCE
    call V_READ
    pop  rdi
    pop  rcx
    ret
; .hz_sec_write  eax = LBA <- the sector at HZ_BOUNCE
.hz_sec_write:
    push rcx
    push rsi
    mov  cl, 1
    mov  rsi, HZ_BOUNCE
    call V_WRITE
    pop  rsi
    pop  rcx
    ret

; .hz_disk_put  edi = first LBA of the area, rsi = byte offset, rdx = buf, rcx = n
;   read-modify-write of every sector the bytes touch
.hz_disk_put:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    mov  ebx, edi
    mov  r12, rsi
    mov  r13, rdx
    mov  r14, rcx
.dp_l:
    test r14, r14
    jz   .dp_d
    mov  rax, r12
    shr  rax, 9
    add  eax, ebx
    mov  ebp, eax                       ; this sector
    call .hz_sec_read
    mov  rdi, r12
    and  edi, 511                       ; offset in the sector
    mov  rcx, 512
    sub  rcx, rdi
    cmp  rcx, r14
    jbe  .dp_c
    mov  rcx, r14
.dp_c:
    add  r12, rcx
    sub  r14, rcx
    add  rdi, HZ_BOUNCE
    mov  rsi, r13
    add  r13, rcx
    rep  movsb
    mov  eax, ebp
    call .hz_sec_write
    jmp  .dp_l
.dp_d:
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    mov  eax, 0
    ret

; .hz_disk_get  edi = first LBA, rsi = byte offset, rdx = buf, rcx = n
.hz_disk_get:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    mov  ebx, edi
    mov  r12, rsi
    mov  r13, rdx
    mov  r14, rcx
.dg_l:
    test r14, r14
    jz   .dg_d
    mov  rax, r12
    shr  rax, 9
    add  eax, ebx
    call .hz_sec_read
    mov  rsi, r12
    and  esi, 511
    mov  rcx, 512
    sub  rcx, rsi
    cmp  rcx, r14
    jbe  .dg_c
    mov  rcx, r14
.dg_c:
    add  r12, rcx
    sub  r14, rcx
    add  rsi, HZ_BOUNCE
    mov  rdi, r13
    add  r13, rcx
    rep  movsb
    jmp  .dg_l
.dg_d:
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret

.hz_strand_lba:                         ; esi = strand -> edi = its first LBA
    mov  edi, esi
    imul edi, edi, HZ_SPS
    add  edi, HZ_LBA + 8
    ret

.hz_io_open:
    mov  eax, 0
    ret

; .hz_io_load  rdi = H, esi = strand, rdx = bytes the signs name (most), rcx = &size -> rax buffer
.hz_io_load:
    push rbx
    push r12
    push r13
    push r14
    mov  rbx, rdi
    mov  r12d, esi
    mov  r13, rdx
    mov  r14, rcx
    mov  qword [r14], 0
    test r13, r13
    jnz  .ml_read
    ; nothing signed: does the strand hold frames anyway?
    mov  esi, r12d
    call .hz_strand_lba
    mov  eax, edi
    call .hz_sec_read
    mov  eax, 0
    cmp  byte [HZ_BOUNCE], SF_VER
    jne  .ml_ret
    mov  qword [r14], 1
    mov  rax, HZ_BOUNCE
    jmp  .ml_ret
.ml_read:
    mov  rax, HZ_SPS * 512
    cmp  r13, rax
    jbe  .ml_fit
    mov  r13, rax
.ml_fit:
    mov  rdi, rbx
    mov  rsi, r13
    call .hz_alloc
    test rax, rax
    jz   .ml_ret
    push rax
    push rax
    mov  esi, r12d
    call .hz_strand_lba
    mov  rsi, 0
    mov  rdx, rax
    mov  rcx, r13
    call .hz_disk_get
    pop  rax
    pop  rax
    mov  [r14], r13
.ml_ret:
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_io_append  rdi = H, esi = strand, rdx = buf, rcx = n -> eax
.hz_io_append:
    push rbx
    push r12
    mov  rbx, rdi
    mov  r12d, esi
    mov  rax, [rbx + H_LEN + r12*8]
    add  rax, rcx
    mov  r8, HZ_SPS * 512
    cmp  rax, r8
    ja   .ma_full
    push rcx
    push rcx
    mov  esi, r12d
    call .hz_strand_lba
    mov  rsi, [rbx + H_LEN + r12*8]
    call .hz_disk_put                   ; rdx, rcx still the buffer and length
    pop  rcx
    pop  rcx
    add  [rbx + H_LEN + r12*8], rcx
    mov  eax, 0
    pop  r12
    pop  rbx
    ret
.ma_full:
    mov  eax, -1
    pop  r12
    pop  rbx
    ret

; The sign log: HZ_SLOG on, its length in the sector at HZ_LBA ('HDGLSLOG',
; u64), written after the record it covers. A record past the length is an
; unfinished statement.
; .hz_io_signs_load  rdi = H, rsi = &size -> rax buffer (0 if empty)
.hz_io_signs_load:
    push rbx
    push r12
    push r13
    mov  rbx, rdi
    mov  r13, rsi
    mov  qword [r13], 0
    mov  eax, HZ_LBA
    call .hz_sec_read
    mov  rax, [HZ_BOUNCE]
    cmp  rax, [.hz_lmagic]
    jne  .sl_none
    mov  r12, [HZ_BOUNCE + 8]
    test r12, r12
    jz   .sl_none
    mov  rax, HZ_SLOG_MAX
    cmp  r12, rax
    jbe  .sl_fit
    mov  r12, rax
.sl_fit:
    mov  rdi, rbx
    mov  rsi, r12
    call .hz_alloc
    test rax, rax
    jz   .sl_none
    push rax
    push rax
    mov  edi, HZ_SLOG
    mov  rsi, 0
    mov  rdx, rax
    mov  rcx, r12
    call .hz_disk_get
    pop  rax
    pop  rax
    mov  [r13], r12
    jmp  .sl_ret
.sl_none:
    mov  eax, 0
.sl_ret:
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_io_signs_len  rsi = length      the length sector, then the disk's cache
.hz_io_signs_len:
    sub  rsp, 24
    mov  rax, [.hz_lmagic]
    mov  [rsp], rax
    mov  [rsp + 8], rsi
    mov  edi, HZ_LBA
    mov  rsi, 0
    mov  rdx, rsp
    mov  ecx, 16
    call .hz_disk_put
    call V_FLUSH
    add  rsp, 24
    ret

; .hz_io_signs_cut  rdi = H, rsi = length
.hz_io_signs_cut:
    jmp  .hz_io_signs_len

; .hz_io_seal_write  rdi = H, rsi = buf, rdx = n, rcx = offset -> eax   record, cache, length
.hz_io_seal_write:
    push r12
    lea  r12, [rcx + rdx]
    mov  rax, HZ_SLOG_MAX
    cmp  r12, rax
    ja   .mw_full
    mov  rax, rsi
    mov  rsi, rcx
    mov  rcx, rdx
    mov  rdx, rax
    mov  edi, HZ_SLOG
    call .hz_disk_put
    call V_FLUSH
    mov  rsi, r12
    call .hz_io_signs_len
    mov  eax, 0
    pop  r12
    ret
.mw_full:
    mov  eax, -1
    pop  r12
    ret

; ════════════════════════════════════════════════════════════════════════════
; METAL SHELL  (Router64> sql ...)
; ════════════════════════════════════════════════════════════════════════════
.hz_puts:                               ; rsi = text
    push rsi
    push rax
.ps_l:
    mov  al, [rsi]
    test al, al
    jz   .ps_d
    call V_SEND
    inc  rsi
    jmp  .ps_l
.ps_d:
    pop  rax
    pop  rsi
    ret
.hz_putn:                               ; rsi = bytes, rcx = n
    push rsi
    push rcx
    push rax
.pn_l:
    test rcx, rcx
    jz   .pn_d
    mov  al, [rsi]
    call V_SEND
    inc  rsi
    dec  rcx
    jmp  .pn_l
.pn_d:
    pop  rax
    pop  rcx
    pop  rsi
    ret
.hz_crlf:
    push rax
    mov  al, 13
    call V_SEND
    mov  al, 10
    call V_SEND
    pop  rax
    ret
.hz_putdec:                             ; rax = unsigned
    push rax
    push rcx
    push rdx
    push rsi
    sub  rsp, 32
    lea  rsi, [rsp + 31]
    mov  byte [rsi], 0
    mov  ecx, 10
.pd2_l:
    mov  edx, 0
    div  rcx
    add  dl, '0'
    dec  rsi
    mov  [rsi], dl
    test rax, rax
    jnz  .pd2_l
    call .hz_puts
    add  rsp, 32
    pop  rsi
    pop  rdx
    pop  rcx
    pop  rax
    ret

; .hz_word  rsi = text -> rsi past leading spaces, rcx = word length
.hz_word:
.wd_sp:
    cmp  byte [rsi], ' '
    jne  .wd_go
    inc  rsi
    jmp  .wd_sp
.wd_go:
    mov  rcx, 0
.wd_l:
    mov  al, [rsi + rcx]
    test al, al
    jz   .wd_d
    cmp  al, ' '
    je   .wd_d
    inc  rcx
    jmp  .wd_l
.wd_d:
    ret

; .hz_is  rsi = word, rcx = its length, rdi = NUL-terminated name -> ZF set if equal
.hz_is:
    push rcx
    push rsi
    push rdi
.is2_l:
    test rcx, rcx
    jz   .is2_end
    mov  al, [rsi]
    cmp  al, [rdi]
    jne  .is2_r
    inc  rsi
    inc  rdi
    dec  rcx
    jmp  .is2_l
.is2_end:
    cmp  byte [rdi], 0
.is2_r:
    pop  rdi
    pop  rsi
    pop  rcx
    ret

; .hz_cut  rsi = word, rcx = length: NUL-terminate it, rsi -> past it
.hz_cut:
    mov  rax, rsi
    add  rsi, rcx
    cmp  byte [rsi], 0
    je   .ct_e
    mov  byte [rsi], 0
    inc  rsi
.ct_e:
    ret

.hz_s_sql    db 'sql',0
.hz_s_open   db 'open',0
.hz_s_close  db 'close',0
.hz_s_put    db 'put',0
.hz_s_get    db 'get',0
.hz_s_del    db 'del',0
.hz_s_begin  db 'begin',0
.hz_s_end    db 'end',0
.hz_s_stat   db 'stat',0
.hz_m_usage  db 'sql open <secret> | put <key> <type> <json> | get <key> | del <key> | begin | end | stat | close | <SQL>',13,10,0
.hz_m_closed db 'sql: no store open (sql open <secret>)',13,10,0
.hz_m_ok     db 'ok',13,10,0
.hz_m_none   db '(none)',13,10,0
.hz_m_fail   db 'sql: failed',13,10,0
.hz_m_refused db 'sql: the store does not match its signs (wrong secret or altered sectors): nothing loaded, writes refused',13,10,0
.hz_m_sealed db 'store: every statement signed and matching. statements ',0
.hz_m_unsealed db 'store: open without signs',13,10,0
.hz_m_rows   db '  live rows ',0
.hz_m_strand db '  strand bytes',0
.hz_m_nosecret db 'sql: open needs a secret',13,10,0
.hz_open_flag db 0


; .hz_shell  rsi = the command line -> eax 1 handled / 0 not ours
.hz_shell:
    push rbx
    push r12
    push r13
    call .hz_word
    lea  rdi, [.hz_s_sql]
    call .hz_is
    jne  .sh_not
    add  rsi, rcx
    call .hz_word
    test rcx, rcx
    jz   .sh_usage
    lea  rdi, [.hz_s_open]
    call .hz_is
    je   .sh_open
    cmp  byte [.hz_open_flag], 0
    jne  .sh_isopen
    lea  rsi, [.hz_m_closed]
    call .hz_puts
    jmp  .sh_yes
.sh_isopen:
    mov  rbx, HZ_MEM
    lea  rdi, [.hz_s_put]
    call .hz_is
    je   .sh_put
    lea  rdi, [.hz_s_get]
    call .hz_is
    je   .sh_get
    lea  rdi, [.hz_s_del]
    call .hz_is
    je   .sh_del
    lea  rdi, [.hz_s_begin]
    call .hz_is
    je   .sh_begin
    lea  rdi, [.hz_s_end]
    call .hz_is
    je   .sh_end
    lea  rdi, [.hz_s_stat]
    call .hz_is
    je   .sh_stat
    lea  rdi, [.hz_s_close]
    call .hz_is
    je   .sh_close
    ; anything else is SQL
    mov  rdi, rbx
    call .hz_sql_exec                   ; rsi = statement text
    jmp  .sh_yes
.sh_usage:
    lea  rsi, [.hz_m_usage]
    call .hz_puts
    jmp  .sh_yes

.sh_open:
    add  rsi, rcx
    call .hz_word
    test rcx, rcx
    jnz  .sh_o1
    lea  rsi, [.hz_m_nosecret]
    call .hz_puts
    jmp  .sh_yes
.sh_o1:
    mov  r12, rsi
    mov  r13, rcx
    cmp  byte [.hz_open_flag], 0
    je   .sh_o2
    mov  rdi, HZ_MEM
    call .hz_flush_all
    mov  byte [.hz_open_flag], 0
.sh_o2:
    mov  rax, cr0                       ; SSE for the authority's doubles
    and  eax, ~4
    or   eax, 2
    mov  cr0, rax
    mov  rax, cr4
    or   eax, 0x600
    mov  cr4, rax
    mov  rdi, HZ_MEM                    ; a fresh state block
    mov  ecx, H_SIZE
    mov  al, 0
    rep  stosb
    mov  rbx, HZ_MEM
    mov  dword [rbx + H_N], 8
    mov  qword [rbx + H_ACUR], HZ_ARENA
    mov  qword [rbx + H_AEND], HZ_MEM_END
    lea  rdi, [rbx + H_PATH]            ; keep the secret (the line buffer is reused)
    mov  rsi, r12
    mov  rcx, r13
    rep  movsb
    lea  rax, [rbx + H_PATH]
    mov  [rbx + H_SECRET], rax
    mov  [rbx + H_SLEN], r13
    mov  rdi, rbx
    call .hz_init
    test eax, eax
    jnz  .sh_failed
    mov  byte [.hz_open_flag], 1
    jmp  .sh_stat

.sh_put:
    add  rsi, rcx
    call .hz_word                       ; key
    test rcx, rcx
    jz   .sh_usage
    call .hz_cut
    mov  r12, rax
    call .hz_word                       ; type
    test rcx, rcx
    jz   .sh_usage
    call .hz_cut
    mov  r13, rax
    call .hz_word                       ; the rest is the json
    mov  r8, rsi
    mov  rdi, rsi
    mov  rsi, -1
    call .hz_strnlen
    mov  r9, rax
    mov  rdi, rbx
    mov  rsi, r12
    mov  rdx, r13
    mov  rcx, 0
    call .hz_put
    jmp  .sh_rc

.sh_get:
    add  rsi, rcx
    call .hz_word
    test rcx, rcx
    jz   .sh_usage
    call .hz_cut
    sub  rsp, 16
    mov  rdi, rbx
    mov  rsi, rax
    mov  rdx, rsp
    lea  rcx, [rsp + 8]
    call .hz_get
    test eax, eax
    jz   .sh_g0
    mov  rsi, [rsp]
    mov  rcx, [rsp + 8]
    call .hz_putn
    call .hz_crlf
    add  rsp, 16
    jmp  .sh_yes
.sh_g0:
    add  rsp, 16
    lea  rsi, [.hz_m_none]
    call .hz_puts
    jmp  .sh_yes

.sh_del:
    add  rsi, rcx
    call .hz_word
    test rcx, rcx
    jz   .sh_usage
    call .hz_cut
    mov  rdi, rbx
    mov  rsi, rax
    call .hz_del
    jmp  .sh_rc

.sh_begin:
    mov  rdi, rbx
    call .hz_begin
    jmp  .sh_okm
.sh_end:
    mov  rdi, rbx
    call .hz_end
    jmp  .sh_rc
.sh_close:
    mov  rdi, rbx
    call .hz_flush_all
    mov  byte [.hz_open_flag], 0
    jmp  .sh_rc

.sh_stat:
    mov  rdi, rbx
    call .hz_state
    cmp  eax, -1
    jne  .sh_st1
    lea  rsi, [.hz_m_refused]
    call .hz_puts
    jmp  .sh_yes
.sh_st1:
    cmp  eax, 1
    je   .sh_st2
    lea  rsi, [.hz_m_unsealed]
    call .hz_puts
    jmp  .sh_yes
.sh_st2:
    lea  rsi, [.hz_m_sealed]
    call .hz_puts
    mov  rax, [rbx + H_STMT]
    call .hz_putdec
    call .hz_crlf
    lea  rsi, [.hz_m_rows]
    call .hz_puts
    mov  rdi, rbx
    call .hz_live
    call .hz_putdec
    call .hz_crlf
    lea  rsi, [.hz_m_strand]
    call .hz_puts
    mov  r12d, 0
.sh_sl:
    cmp  r12d, [rbx + H_N]
    jae  .sh_sld
    mov  al, ' '
    call V_SEND
    mov  rax, [rbx + H_LEN + r12*8]
    call .hz_putdec
    inc  r12d
    jmp  .sh_sl
.sh_sld:
    call .hz_crlf
    jmp  .sh_yes

.sh_rc:
    cmp  eax, ERR_SEAL
    je   .sh_ref
    test eax, eax
    jnz  .sh_failed
.sh_okm:
    lea  rsi, [.hz_m_ok]
    call .hz_puts
    jmp  .sh_yes
.sh_ref:
    lea  rsi, [.hz_m_refused]
    call .hz_puts
    jmp  .sh_yes
.sh_failed:
    lea  rsi, [.hz_m_fail]
    call .hz_puts
.sh_yes:
    mov  eax, 1
    pop  r13
    pop  r12
    pop  rbx
    ret
.sh_not:
    mov  eax, 0
    pop  r13
    pop  r12
    pop  rbx
    ret
hz_end:
%endif
%ifndef HZ_METAL
; ════════════════════════════════════════════════════════════════════════════
; HOSTED I/O  (Linux syscalls, no libc)
; ════════════════════════════════════════════════════════════════════════════
%define SYS_write     1
%define SYS_open      2
%define SYS_close     3
%define SYS_fstat     5
%define SYS_mmap      9
%define SYS_munmap    11
%define SYS_pread     17
%define SYS_pwrite    18
%define SYS_ftruncate 77
%define SYS_mkdir     83
%define SYS_clock     228
%define CHUNK         (64*1024*1024)

; .hz_mmap  rsi = n -> rax (0 = fail), anonymous, zeroed
.hz_mmap:
    push rdi
    mov  eax, SYS_mmap
    mov  rdi, 0
    mov  edx, 3                         ; read | write
    mov  r10d, 0x4022                   ; private | anonymous | noreserve
    mov  r8, -1
    mov  r9, 0
    syscall
    pop  rdi
    cmp  rax, -4096
    jb   .mm_ok
    mov  eax, 0
.mm_ok:
    ret

.hz_table_alloc:                        ; rdi = H, rsi = bytes -> rax zeroed
    jmp  .hz_mmap
.hz_table_free:                         ; rdi = ptr, rsi = bytes
    mov  eax, SYS_munmap
    syscall
    ret

; .hz_arena_grow  rdi = H, rsi = need -> eax 0 / -1   a new chunk, linked for close
.hz_arena_grow:
    push rbx
    mov  rbx, rdi
    lea  rsi, [rsi + 16]
    cmp  rsi, CHUNK
    jae  .ag_n
    mov  esi, CHUNK
.ag_n:
    push rsi
    push rsi
    call .hz_mmap
    pop  rsi
    pop  rsi
    test rax, rax
    jz   .ag_fail
    mov  rcx, [rbx + H_CHUNKS]          ; chunk header: next, size
    mov  [rax], rcx
    mov  [rax + 8], rsi
    mov  [rbx + H_CHUNKS], rax
    lea  rcx, [rax + 16]
    mov  [rbx + H_ACUR], rcx
    add  rax, rsi
    mov  [rbx + H_AEND], rax
    mov  eax, 0
    pop  rbx
    ret
.ag_fail:
    mov  eax, -1
    pop  rbx
    ret

; .hz_now_ms -> rax    milliseconds since the epoch (hz_clock_ms if set)
.hz_now_ms:
    mov  rax, [rel hz_clock_ms]
    test rax, rax
    jnz  .nm_r
    push rdi
    push rsi
    push rcx
    push rdx
    push r11
    sub  rsp, 24
    mov  eax, SYS_clock
    mov  edi, 0                         ; CLOCK_REALTIME
    mov  rsi, rsp
    syscall
    mov  rax, [rsp]
    imul rax, rax, 1000
    mov  rcx, rax
    mov  rax, [rsp + 8]
    mov  rdx, 0
    mov  r11d, 1000000
    div  r11
    add  rax, rcx
    add  rsp, 24
    pop  r11
    pop  rdx
    pop  rcx
    pop  rsi
    pop  rdi
.nm_r:
    ret

; .hz_path  rdi = H, esi = strand (-1 = seal) -> rax = H_PATH, NUL-terminated
.hz_path:
    push rbx
    push r12
    mov  rbx, rdi
    mov  r12d, esi
    lea  rdi, [rbx + H_PATH]
    lea  rsi, [rbx + H_DIR]
.pa_d:
    mov  al, [rsi]
    test al, al
    jz   .pa_ds
    mov  [rdi], al
    inc  rsi
    inc  rdi
    jmp  .pa_d
.pa_ds:
    mov  byte [rdi], '/'
    inc  rdi
    cmp  r12d, -1
    jne  .pa_strand
    lea  rsi, [.hz_sname]
    jmp  .pa_cat
.pa_strand:
    mov  rax, 'strand_'
    mov  [rdi], rax
    add  rdi, 7
    mov  eax, r12d                      ; decimal
    mov  ecx, 10
    cmp  eax, 10
    jb   .pa_1
    mov  edx, 0
    div  ecx
    add  al, '0'
    mov  [rdi], al
    inc  rdi
    mov  eax, edx
.pa_1:
    add  al, '0'
    mov  [rdi], al
    inc  rdi
    cmp  r12d, 8
    jae  .pa_ext
    mov  byte [rdi], '_'
    inc  rdi
    mov  eax, r12d
    imul eax, eax, 12
    lea  rsi, [.hz_names]
    add  rsi, rax
.pa_nm:
    mov  al, [rsi]
    test al, al
    jz   .pa_ext
    mov  [rdi], al
    inc  rsi
    inc  rdi
    jmp  .pa_nm
.pa_ext:
    mov  rax, '.hdgl'
    mov  [rdi], rax                     ; with its NUL
    jmp  .pa_done
.pa_cat:
    mov  al, [rsi]
    mov  [rdi], al
    inc  rsi
    inc  rdi
    test al, al
    jnz  .pa_cat
.pa_done:
    lea  rax, [rbx + H_PATH]
    pop  r12
    pop  rbx
    ret

; .hz_io_open  rdi = H -> eax   mkdir, open every strand file and seal.hdgl
.hz_io_open:
    push rbx
    push r12
    mov  rbx, rdi
    mov  eax, SYS_mkdir
    lea  rdi, [rbx + H_DIR]
    mov  esi, 0o755
    syscall
    mov  r12d, 0
.io_l:
    cmp  r12d, [rbx + H_N]
    jae  .io_seal
    mov  rdi, rbx
    mov  esi, r12d
    call .hz_path
    mov  rdi, rax
    mov  eax, SYS_open
    mov  esi, 0o102                     ; read-write | create
    mov  edx, 0o644
    syscall
    test rax, rax
    js   .io_fail
    mov  [rbx + H_FD + r12*8], rax
    inc  r12d
    jmp  .io_l
.io_seal:
    mov  qword [rbx + H_SEALFD], -1
    cmp  byte [rbx + H_ON], 0
    je   .io_ok
    mov  rdi, rbx
    mov  esi, -1
    call .hz_path
    mov  rdi, rax
    mov  eax, SYS_open
    mov  esi, 0o102
    mov  edx, 0o644
    syscall
    test rax, rax
    js   .io_fail
    mov  [rbx + H_SEALFD], rax
.io_ok:
    mov  eax, 0
    pop  r12
    pop  rbx
    ret
.io_fail:
    mov  eax, -1
    pop  r12
    pop  rbx
    ret

; .hz_io_load  rdi = H, esi = strand, rdx = (unused hosted), rcx = &size -> rax buffer (0 if empty)
.hz_io_load:
    push rbx
    push r12
    push r13
    mov  rbx, rdi
    mov  r12d, esi
    mov  r13, rcx
    sub  rsp, 160                       ; struct stat
    mov  eax, SYS_fstat
    mov  rdi, [rbx + H_FD + r12*8]
    mov  rsi, rsp
    syscall
    mov  rsi, [rsp + 48]                ; st_size
    add  rsp, 160
    mov  rax, 0
    mov  qword [r13], 0
    test rsi, rsi
    jle  .ld_ret
    mov  [r13], rsi
    mov  eax, SYS_mmap                  ; the file, read only, private
    mov  rdi, 0
    mov  edx, 1
    mov  r10d, 2
    mov  r8, [rbx + H_FD + r12*8]
    mov  r9, 0
    syscall
    cmp  rax, -4096
    jb   .ld_ret
    mov  qword [r13], 0
    mov  eax, 0
.ld_ret:
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_io_unload  rdi = H, rsi = buffer, rdx = size
.hz_io_unload:
    test rsi, rsi
    jz   .ul_r
    mov  rdi, rsi
    mov  rsi, rdx
    mov  eax, SYS_munmap
    syscall
.ul_r:
    ret

; .hz_io_truncate  rdi = H, esi = strand, rdx = length   (only ever shortens)
.hz_io_truncate:
    push rbx
    push r12
    mov  ecx, esi
    mov  rbx, [rdi + H_FD + rcx*8]
    mov  r12, rdx
    sub  rsp, 152
    mov  eax, SYS_fstat
    mov  rdi, rbx
    mov  rsi, rsp
    syscall
    mov  rax, [rsp + 48]
    add  rsp, 152
    cmp  rax, r12
    jbe  .tr_r
    mov  eax, SYS_ftruncate
    mov  rdi, rbx
    mov  rsi, r12
    syscall
.tr_r:
    pop  r12
    pop  rbx
    ret

; .hz_io_append  rdi = H, esi = strand, rdx = buf, rcx = n -> eax   at the strand's end
.hz_io_append:
    push rbx
    push r12
    push r13
    push r14
    mov  rbx, rdi
    mov  r12d, esi
    mov  r13, rdx
    mov  r14, rcx
.ap_w:
    test r14, r14
    jz   .apw_ok
    mov  eax, SYS_pwrite
    mov  rdi, [rbx + H_FD + r12*8]
    mov  rsi, r13
    mov  rdx, r14
    mov  r10, [rbx + H_LEN + r12*8]
    syscall
    test rax, rax
    jle  .apw_fail
    add  r13, rax
    sub  r14, rax
    add  [rbx + H_LEN + r12*8], rax
    jmp  .ap_w
.apw_ok:
    mov  eax, 0
    jmp  .apw_r
.apw_fail:
    mov  eax, -1
.apw_r:
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_io_seal_write  rdi = H, rsi = buf, rdx = n, rcx = offset -> eax
.hz_io_seal_write:
    mov  r10, rcx
    mov  rdi, [rdi + H_SEALFD]
    mov  eax, SYS_pwrite
    push rdx
    push rdx
    syscall
    pop  rdx
    pop  rdx
    cmp  rax, rdx
    mov  eax, 0
    je   .sw2_r
    mov  eax, -1
.sw2_r:
    ret

; .hz_io_signs_load  rdi = H, rsi = &size -> rax buffer (0 if empty)   signs.hdgl, mapped
.hz_io_signs_load:
    push rbx
    push r13
    mov  rbx, rdi
    mov  r13, rsi
    sub  rsp, 152                       ; struct stat
    mov  eax, SYS_fstat
    mov  rdi, [rbx + H_SEALFD]
    mov  rsi, rsp
    syscall
    mov  rsi, [rsp + 48]                ; st_size
    add  rsp, 152
    mov  rax, 0
    mov  qword [r13], 0
    test rsi, rsi
    jle  .sl_ret
    mov  [r13], rsi
    mov  eax, SYS_mmap
    mov  rdi, 0
    mov  edx, 1
    mov  r10d, 2
    mov  r8, [rbx + H_SEALFD]
    mov  r9, 0
    syscall
    cmp  rax, -4096
    jb   .sl_ret
    mov  qword [r13], 0
    mov  eax, 0
.sl_ret:
    pop  r13
    pop  rbx
    ret

; .hz_io_signs_cut  rdi = H, rsi = length      a torn record cut off
.hz_io_signs_cut:
    mov  rdi, [rdi + H_SEALFD]
    mov  eax, SYS_ftruncate
    syscall
    ret

; ── exported entry points (System V) ───────────────────────────────────────
global hz_open, hz_close, hz_put, hz_del, hz_get, hz_begin, hz_end, hz_flush
global hz_state, hz_live, hz_each, hz_phi_tau, hz_record_key, hz_record_json, hz_sql
global hz_prepare, hz_bind_int, hz_bind_text, hz_bind_null, hz_bind_count, hz_step, hz_reset, hz_finalize
global hz_column_count, hz_column_name, hz_column_type, hz_column_int, hz_column_text, hz_errmsg

; void *hz_open(const char *dir, const char *secret, size_t slen, uint32_t strands)
hz_open:
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov  r12, rdi
    mov  r13, rsi
    mov  r14, rdx
    mov  r15d, ecx
    test r15d, r15d                     ; 0 = 8 strands; round up to a power of two
    jnz  .o_p2
    mov  r15d, 8
.o_p2:
    mov  eax, 1
.o_p2l:
    cmp  eax, r15d
    jae  .o_p2d
    shl  eax, 1
    jmp  .o_p2l
.o_p2d:
    mov  r15d, eax
    mov  ebx, 0
    cmp  r15d, NSTR_MAX
    ja   .o_ret
    test r13, r13
    jnz  .o_sec
    mov  r14, 0
.o_sec:
    mov  esi, H_SIZE
    call hz_core.hz_mmap
    test rax, rax
    jz   .o_ret
    mov  rbx, rax
    mov  [rbx + H_N], r15d
    mov  [rbx + H_SECRET], r13
    mov  [rbx + H_SLEN], r14
    lea  rdi, [rbx + H_DIR]
    mov  rsi, r12
    mov  ecx, 0
.o_dir:
    mov  al, [rsi + rcx]
    mov  [rdi + rcx], al
    inc  ecx
    test al, al
    jz   .o_dird
    cmp  ecx, 500
    jb   .o_dir
    mov  byte [rdi + rcx], 0
.o_dird:
    mov  rdi, rbx
    call hz_core.hz_init
    test eax, eax
    jz   .o_ret
    mov  rdi, rbx
    call hz_close
    mov  ebx, 0
.o_ret:
    mov  rax, rbx
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret

; void hz_close(void *h)    write what is staged, seal, close, unmap
hz_close:
    push rbx
    push r12
    mov  rbx, rdi
    test rbx, rbx
    jz   .c_r
    cmp  qword [rbx + H_INDEX], 0
    je   .c_fds
    mov  rdi, rbx
    call hz_core.hz_flush_all
.c_fds:
    mov  r12d, 0
.c_l:
    cmp  r12d, [rbx + H_N]
    jae  .c_seal
    mov  rdi, [rbx + H_FD + r12*8]
    test rdi, rdi
    jle  .c_n
    mov  eax, SYS_close
    syscall
.c_n:
    inc  r12d
    jmp  .c_l
.c_seal:
    mov  rdi, [rbx + H_SEALFD]
    test rdi, rdi
    jle  .c_idx
    mov  eax, SYS_close
    syscall
.c_idx:
    mov  rdi, [rbx + H_INDEX]
    test rdi, rdi
    jz   .c_chunks
    mov  esi, [rbx + H_ICAP]
    shl  rsi, 4
    mov  eax, SYS_munmap
    syscall
.c_chunks:
    mov  r12, [rbx + H_CHUNKS]
.c_ch:
    test r12, r12
    jz   .c_self
    mov  rdi, r12
    mov  rsi, [r12 + 8]
    mov  r12, [r12]
    mov  eax, SYS_munmap
    syscall
    jmp  .c_ch
.c_self:
    mov  rdi, rbx
    mov  esi, H_SIZE
    mov  eax, SYS_munmap
    syscall
.c_r:
    pop  r12
    pop  rbx
    ret

hz_put:     jmp  hz_core.hz_put
hz_del:     jmp  hz_core.hz_del
hz_get:     jmp  hz_core.hz_get
hz_begin:   jmp  hz_core.hz_begin
hz_end:     jmp  hz_core.hz_end
hz_flush:   jmp  hz_core.hz_flush
hz_state:   jmp  hz_core.hz_state
hz_live:    jmp  hz_core.hz_live
hz_each:    jmp  hz_core.hz_each
hz_phi_tau: jmp  hz_core.hz_phi_tau
hz_sql:     jmp  hz_core.hz_sql_exec    ; int hz_sql(void *h, const char *text): rows to stdout
; prepared statements: the sqlite3 shape (see hdgl_sql.asm)
hz_prepare:      jmp  hz_core.hz_prepare
hz_bind_int:     jmp  hz_core.hz_bind_int
hz_bind_text:    jmp  hz_core.hz_bind_text
hz_bind_null:    jmp  hz_core.hz_bind_null
hz_bind_count:   jmp  hz_core.hz_bind_count
hz_step:         jmp  hz_core.hz_step
hz_reset:        jmp  hz_core.hz_sreset
hz_finalize:     jmp  hz_core.hz_finalize
hz_column_count: jmp  hz_core.hz_column_count
hz_column_name:  jmp  hz_core.hz_column_name
hz_column_type:  jmp  hz_core.hz_column_type
hz_column_int:   jmp  hz_core.hz_column_int
hz_column_text:  jmp  hz_core.hz_column_text
hz_errmsg:       jmp  hz_core.hz_errmsg
; record accessors for C callers
hz_record_key:                          ; rdi = record -> rax key (NUL-terminated)
    mov  rax, [rdi + R_KEY]
    ret
hz_record_json:                         ; rdi = record, rsi = &len -> rax json
    mov  eax, [rdi + R_JLEN]
    mov  [rsi], rax
    mov  rax, [rdi + R_JSON]
    ret

section .note.GNU-stack noalloc noexec nowrite progbits
%endif
