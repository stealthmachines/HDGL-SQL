; ============================================================================
; hdgl_sql.asm  —  the SQL words of HDGL-SQL v0.4, hand-written x86-64 (NASM)
;
; Included by hdgl_store.asm (same scope, both builds). It reads and writes
; the same records the C front end (src/hdgl_sql.c) does, so a database made
; by either is read by the other:
;   table schema   key "__schema/<t>", type "__schema",
;                  json {"name":"<t>","sql":"<the CREATE TABLE text>"}
;   row            key "<t>/<pk>", type "<t>", json {"col":value,...} in
;                  schema column order, lattice parent from REFERENCES
;
;   CREATE TABLE [IF NOT EXISTS] t (col [type] [PRIMARY KEY] [NOT NULL]
;                [DEFAULT v] [REFERENCES u], ..., [PRIMARY KEY (col)])
;   DROP TABLE [IF EXISTS] t
;   INSERT [OR REPLACE | OR IGNORE] INTO t [(cols)] VALUES (...), (...)
;   SELECT * | COUNT(*) | col, ... FROM t [WHERE col = v]
;   UPDATE t SET col = v, ... [WHERE col = v]
;   DELETE FROM t [WHERE col = v]
;   BEGIN / COMMIT
; Values: integers, 'text' ('' for a quote), NULL. An integer past 64 bits
; (up to |v| < 2^4095, as the C build holds exactly) is kept as its digits
; and written as them: no wrap and no conversion. Plain SELECTs list rows
; by primary key (numbers in number order). Each statement is one sign.
; Not here (the C build has them): expressions, joins, grouping, ordering
; words, LIMIT, real numbers.
; ============================================================================

; context block, in the state block at H + Q
%define Q          8192
%define Q_P        (Q + 0)      ; cursor
%define Q_TOK      (Q + 8)      ; token start
%define Q_TLEN     (Q + 16)
%define Q_TTYP     (Q + 24)     ; 0 end, 1 word, 2 number, 3 'text', 4 mark
%define Q_NCOL     (Q + 32)
%define Q_PK       (Q + 36)     ; primary key column, -1 = rowid
%define Q_TNAME    (Q + 40)
%define Q_TNLEN    (Q + 48)
%define Q_REFC     (Q + 56)     ; REFERENCES column, -1 = none
%define Q_COLS     (Q + 64)     ; 16 x 48: name, len, flags, reft, reftlen, default slot index
%define C_SZ       48
%define Q_VALS     (Q + 832)    ; 16 x 24: type, ptr / int, len
%define V_SZ       24
%define Q_MASK     (Q + 1216)   ; columns given (bits)
%define Q_WCOL     (Q + 1224)   ; WHERE column, -1 = none
%define Q_WVAL     (Q + 1232)   ; WHERE value (24)
%define Q_SCB      (Q + 1256)   ; schema text buffer
%define Q_SCBCAP   (Q + 1264)
%define Q_JB       (Q + 1272)   ; json being built
%define Q_JCAP     (Q + 1280)
%define Q_JLEN     (Q + 1288)
%define Q_ROWS     (Q + 1296)   ; record* collected
%define Q_RCAP     (Q + 1304)
%define Q_RN       (Q + 1312)
%define Q_ERR      (Q + 1320)
%define Q_RET      (Q + 1328)   ; rsp to unwind to on an error
%define Q_SELN     (Q + 1336)   ; selected columns (-1 = COUNT(*))
%define Q_SELC     (Q + 1344)   ; 16 x 4
%define Q_RID      (Q + 1408)   ; next rowid (0 = not known yet)
%define Q_CONF     (Q + 1416)   ; 0 error, 1 replace, 2 ignore
%define Q_STMT     (Q + 1424)   ; statement start (CREATE text)
%define Q_KEY      (Q + 1432)   ; key buffer (1100)
%define Q_TMP      (Q + 2540)   ; small text (64)
%define Q_DEF      (Q + 2608)   ; 16 x 24 default values
%define Q_REFH     (Q + 2992)   ; 17
%define Q_OB       (Q + 3016)   ; hosted output buffer
%define Q_OLEN     (Q + 3024)
%define Q_INB      (Q + 3032)   ; in a BEGIN ... COMMIT
%define Q_RID0     (Q + 3040)   ; next rowid when the statement began
%define Q_DEPTH    (Q + 3048)   ; statement depth when the statement began
%define Q_TZ       (Q + 3056)   ; the table name, NUL-terminated (32)
%define Q_PHIS     (Q + 3088)   ; phi of each row of this INSERT (512)
%define Q_NPH      (Q + 7184)
%define Q_PKB      (Q + 7192)   ; primary key text, '' folded (1104)
%define Q_REFP     (Q + 8296)   ; the row's lattice parent (16 hex) or 0
%define Q_RIDK     (Q + 8304)   ; byte: Q_RID known (it can be 0 or below)
%define Q_RID0K    (Q + 8305)   ; byte: Q_RID0 known
%define Q_WROTE    (Q + 8306)
%define Q_NOSORT   (Q + 8307)   ; byte: COUNT(*) needs no key order
%define Q_TC       (Q + 8312)   ; ptr: table cache, TC_MAX entries (schema parsed + column snapshot)
%define Q_CUR      (Q + 8320)   ; the statement's table entry, 0 = none
%define Q_TCN      (Q + 8328)   ; next entry to reuse
%define Q_SNAPG    (Q + 8336)   ; u32 snapshot tags handed out
%define Q_RIX      (Q + 8344)   ; ptr: u32 row numbers a scan kept
%define Q_RIXCAP   (Q + 8352)
%define Q_RIXV     (Q + 8360)   ; byte: Q_ROWS came from the snapshot Q_SNAP, rows in Q_RIX
%define Q_SNAP     (Q + 8368)
%define Q_PSTMT    (Q + 8376)   ; the prepared statement whose bindings '?' reads
%define Q_PIX      (Q + 8384)   ; the next '?'
%define Q_CAP      (Q + 8392)   ; a prepared statement taking a SELECT's rows (no output)
%define Q_LASTPAR  (Q + 8400)   ; the '?' the last value came from, -1 = a literal
%define Q_SREC     (Q + 8408)   ; the statement table's schema record
%define Q_PFREE    (Q + 8416)   ; finished prepared statements, to reuse
%define Q_WPAR     (Q + 8424)   ; the '?' of WHERE's value, -1 = none
%define Q_COLLPK   (Q + 8432)   ; byte: the rows came from one primary-key probe
%define Q_EMSG     (Q + 8440)   ; the last error, NUL-terminated (256)
%define Q_PIX0     (Q + 8696)   ; the next '?' where VALUES starts (both passes read them)
%define Q_SZ       8704

; prepared statement
%define PMAX       32
%define ST_H       0
%define ST_TEXT    8
%define ST_TCAP    16
%define ST_NPAR    24           ; u32
%define ST_STATE   28           ; u32: 0 ready, 1 rows, 2 done, 3 finalized
%define ST_NEXT    32
%define ST_POS     40
%define ST_BIND    48           ; PMAX x 24: value slots (as Q_VALS)
%define ST_PB      816          ; PMAX x 16: each bound text's own buffer, cap
%define ST_ROWS    1328
%define ST_RCAP    1336
%define ST_RN      1344
%define ST_KIND    1352         ; 0 no rows, 1 rows, 2 COUNT(*)
%define ST_COUNT   1360
%define ST_NCOL    1368
%define ST_SELC    1376         ; 16 x 4
%define ST_CN      1440         ; 16 x 16: column name, length
%define ST_LANE    1696         ; 1 = key lane (SELECT ... WHERE pk = ?)
%define ST_LPAR    1704
%define ST_ENTRY   1712
%define ST_SREC    1720
%define ST_TXT     1728         ; column text handed out
%define ST_TXCAP   1736
%define ST_VMUT    1744         ; H_MUT + 1 when the lane last checked the schema
%define ST_FROW    1752         ; the row whose columns ST_FCOL holds (-1 none)
%define ST_FCOL    1760         ; 16 x 32: raw value ptr, raw length (0 NULL), text offset, text length
%define ST_VTCN    2272         ; Q_TCN then (no schema cache entry reused since)
%define ST_TNL     2280         ; the table name's length
%define ST_LAFF     2288         ; byte: the lane's key column is INTEGER (bound text -?digits is a number)
%define ST_SIZE    2296

%define SQLITE_ROW  100
%define SQLITE_DONE 101

; table cache entry
%define TC_MAX     16
%define E_NAME     0            ; 32, NUL-terminated
%define E_JSON     32           ; the schema record's JSON, as parsed (copy)
%define E_JLEN     40
%define E_SQL      48           ; the CREATE text, unescaped: column names point here
%define E_NCOL     56
%define E_PK       60
%define E_REFC     64
%define E_SNAP     72
%define E_COLS     80           ; Q_COLS (16 x 48)
%define E_DEF      848          ; Q_DEF (16 x 24)
%define E_SIZE     1232

; column snapshot: every live row of one table, its columns side by side
%define S_TAG      0            ; u32, also in each row's record (R_STAG)
%define S_MUT      8            ; H_MUT it has caught up to
%define S_TMOVE    16
%define S_N        24           ; rows (dead ones too)
%define S_CAP      32
%define S_RECS     40           ; record* [cap]
%define S_KEYS     48           ; [cap] x 16: number, kind (0 dead, 1 number, 2 text)
%define S_CELLS    56           ; [ncol][cap] x 16: JSON value ptr, u32 len, u32 hash
%define S_NCOL     64
%define S_MAX      72           ; largest number key
%define S_MAXK     80           ; 0 not known, 1 S_MAX, 2 no number keys
%define S_DEAD     88
%define S_SIZE     96
%define Q_PHMAX    512
%ifndef SYS_write
%define SYS_write  1
%endif

; value types
%define T_NONE 0
%define T_NULL 1
%define T_INT  2
%define T_TEXT 3
%define T_DIG  4                ; an integer past 64 bits: its digits, kept as written (ptr, length)
%define T_NDIG 5                ;  the same, negative (the '-' is not in the digits)

; ── output ─────────────────────────────────────────────────────────────────
; .q_out  rdi = H, rsi = bytes, rcx = n
.q_out:
%ifdef HZ_METAL
    jmp  .hz_putn
%else
    push rbx
    push r12
    push r13
    mov  rbx, rdi
    mov  r12, rsi
    mov  r13, rcx
    mov  rax, [rbx + Q_OLEN]
    add  rax, r13
    cmp  rax, 65536
    jbe  .qo_fit
    mov  rdi, rbx
    call .q_flush_out
    cmp  r13, 65536
    jbe  .qo_fit
    mov  eax, SYS_write                 ; bigger than the buffer: straight out
    mov  edi, 1
    mov  rsi, r12
    mov  rdx, r13
    syscall
    jmp  .qo_r
.qo_fit:
    mov  rdi, [rbx + Q_OB]
    add  rdi, [rbx + Q_OLEN]
    mov  rsi, r12
    mov  rcx, r13
    rep  movsb
    add  [rbx + Q_OLEN], r13
.qo_r:
    pop  r13
    pop  r12
    pop  rbx
    ret
.q_flush_out:
    push rbx
    mov  rbx, rdi
    mov  rsi, [rbx + Q_OB]
    mov  rdx, [rbx + Q_OLEN]
.qf_l:
    test rdx, rdx
    jz   .qf_d
    mov  eax, SYS_write
    mov  edi, 1
    push rsi
    push rdx
    syscall
    pop  rdx
    pop  rsi
    test rax, rax
    jle  .qf_d
    add  rsi, rax
    sub  rdx, rax
    jmp  .qf_l
.qf_d:
    mov  qword [rbx + Q_OLEN], 0
    pop  rbx
    ret
%endif
.q_outc:                                ; rdi = H, al = byte
    push rax
    mov  rsi, rsp
    mov  ecx, 1
    call .q_out
    pop  rax
    ret
.q_nl:                                  ; end of a row
%ifdef HZ_METAL
    jmp  .hz_crlf
%else
    mov  al, 10
    jmp  .q_outc
%endif
.q_outz:                                ; rdi = H, rsi = NUL-terminated
    push rdi
    push rsi
    mov  rdi, rsi
    mov  rsi, -1
    call .hz_strnlen
    mov  rcx, rax
    pop  rsi
    pop  rdi
    jmp  .q_out

; ── errors: unwind to the statement's start ────────────────────────────────
; .q_fail  rbx = H, rsi = message (NUL-terminated); a second part in rdx/rcx (or 0)
.q_fail:
    mov  [rbx + Q_ERR], rsi
    mov  [rbx + Q_TMP], rdx
    mov  [rbx + Q_TMP + 8], rcx
    mov  rsp, [rbx + Q_RET]
    jmp  .sql_error

; ── tokens ─────────────────────────────────────────────────────────────────
; .q_next  rbx = H     the next token into Q_TOK / Q_TLEN / Q_TTYP
.q_next:
    mov  rsi, [rbx + Q_P]
.qn_sp:
    movzx eax, byte [rsi]
    cmp  al, ' '
    je   .qn_skip
    cmp  al, 9
    je   .qn_skip
    cmp  al, 10
    je   .qn_skip
    cmp  al, 13
    je   .qn_skip
    jmp  .qn_go
.qn_skip:
    inc  rsi
    jmp  .qn_sp
.qn_go:
    mov  [rbx + Q_TOK], rsi
    mov  rdx, rsi
    test al, al
    jz   .qn_end
    cmp  al, ';'
    je   .qn_end
    cmp  al, 0x27                       ; '
    je   .qn_str
    cmp  al, '-'
    jne  .qn_nm
    movzx ecx, byte [rsi + 1]
    sub  ecx, '0'
    cmp  ecx, 9
    ja   .qn_mark
    inc  rdx
    jmp  .qn_dig
.qn_nm:
    mov  ecx, eax
    sub  ecx, '0'
    cmp  ecx, 9
    jbe  .qn_dig
    call .q_isword
    jc   .qn_word
.qn_mark:
    inc  rdx
    mov  qword [rbx + Q_TTYP], 4
    jmp  .qn_set
.qn_dig:
    movzx ecx, byte [rdx]
    sub  ecx, '0'
    cmp  ecx, 9
    ja   .qn_dd
    inc  rdx
    jmp  .qn_dig
.qn_dd:
    mov  qword [rbx + Q_TTYP], 2
    movzx eax, byte [rdx]               ; 1.5 or 1e3: a real number
    cmp  al, '.'
    je   .qn_real
    or   al, 0x20
    cmp  al, 'e'
    je   .qn_real
    jmp  .qn_set
.qn_word:
    inc  rdx
    movzx eax, byte [rdx]
    call .q_isword
    jc   .qn_word
    mov  ecx, eax
    sub  ecx, '0'
    cmp  ecx, 9
    jbe  .qn_word
    mov  qword [rbx + Q_TTYP], 1
    jmp  .qn_set
.qn_str:
    inc  rdx
.qn_sl:
    movzx eax, byte [rdx]
    test al, al
    jz   .qn_unterm
    inc  rdx
    cmp  al, 0x27
    jne  .qn_sl
    cmp  byte [rdx], 0x27               ; '' is a quote inside
    jne  .qn_sd
    inc  rdx
    jmp  .qn_sl
.qn_sd:
    mov  qword [rbx + Q_TTYP], 3
    jmp  .qn_set
.qn_end:
    mov  qword [rbx + Q_TTYP], 0
.qn_set:
    mov  rax, rdx
    sub  rax, [rbx + Q_TOK]
    mov  [rbx + Q_TLEN], rax
    mov  [rbx + Q_P], rdx
    ret
.qn_unterm:
    lea  rsi, [.q_e_unterm]
    mov  rdx, 0
    jmp  .q_fail
.qn_real:
    lea  rsi, [.q_e_real]
    mov  rdx, 0
    jmp  .q_fail

.q_isword:                              ; al -> CF set for A-Z a-z _
    push rax
    cmp  al, '_'
    je   .iw_y
    or   al, 0x20
    sub  al, 'a'
    cmp  al, 26
    jb   .iw_y
    pop  rax
    clc
    ret
.iw_y:
    pop  rax
    stc
    ret

; .q_kw  rbx = H, rdi = keyword (upper case, NUL-terminated) -> ZF set if the token is it
.q_kw:
    cmp  qword [rbx + Q_TTYP], 1
    jne  .kw_r
    mov  rsi, [rbx + Q_TOK]
    mov  rcx, [rbx + Q_TLEN]
.kw_l:
    test rcx, rcx
    jz   .kw_end
    mov  al, [rsi]
    cmp  al, 'a'
    jb   .kw_u
    cmp  al, 'z'
    ja   .kw_u
    sub  al, 32
.kw_u:
    cmp  al, [rdi]
    jne  .kw_r
    inc  rsi
    inc  rdi
    dec  rcx
    jmp  .kw_l
.kw_end:
    cmp  byte [rdi], 0
.kw_r:
    ret

; .q_want  rbx = H, rdi = keyword: it, then the next token; else an error
.q_want:
    push rdi
    call .q_kw
    pop  rdx
    jne  .qw_no
    jmp  .q_next
.qw_no:
    lea  rsi, [.q_e_expected]
    mov  rcx, -1                        ; rdx = the word wanted
    jmp  .q_fail

; .q_mark  rbx = H, al = mark -> ZF set if the token is that mark
.q_mark:
    cmp  qword [rbx + Q_TTYP], 4
    jne  .mk_r
    mov  rsi, [rbx + Q_TOK]
    cmp  [rsi], al
.mk_r:
    ret
.q_wantm:                               ; al = mark: it, then the next token
    push rax
    call .q_mark
    pop  rax
    jne  .qwm_no
    jmp  .q_next
.qwm_no:
    mov  [rbx + Q_TMP + 16], al
    mov  byte [rbx + Q_TMP + 17], 0
    lea  rdx, [rbx + Q_TMP + 16]
    lea  rsi, [.q_e_expected]
    mov  rcx, -1
    jmp  .q_fail

; .q_name  rbx = H -> rsi = word, rcx = length, then the next token (error if not a word)
.q_name:
    cmp  qword [rbx + Q_TTYP], 1
    jne  .qnm_no
    mov  rsi, [rbx + Q_TOK]
    mov  rcx, [rbx + Q_TLEN]
    push rsi
    push rcx
    call .q_next
    pop  rcx
    pop  rsi
    ret
.qnm_no:
    lea  rsi, [.q_e_name]
    mov  rdx, 0
    jmp  .q_fail

; .q_eq  rsi/rcx vs rdi/rdx, case-insensitive -> ZF
.q_eq:
    cmp  rcx, rdx
    jne  .qe_r
.qe_l:
    test rcx, rcx
    jz   .qe_r
    mov  al, [rsi]
    mov  ah, [rdi]
    or   ax, 0x2020
    cmp  al, ah
    jne  .qe_r
    inc  rsi
    inc  rdi
    dec  rcx
    jmp  .qe_l
.qe_r:
    ret

; .q_value  rbx = H, rdi = value slot     a literal: number, 'text' or NULL
.q_value:
    push r12
    mov  r12, rdi
    mov  rax, [rbx + Q_TTYP]
    cmp  rax, 4
    jne  .qv_lit
    mov  rcx, [rbx + Q_TOK]
    cmp  byte [rcx], '?'
    jne  .qv_bad
    mov  rcx, [rbx + Q_PSTMT]           ; '?': the bound value
    test rcx, rcx
    jz   .qv_nopar
    mov  rax, [rbx + Q_PIX]
    cmp  eax, [rcx + ST_NPAR]
    jae  .qv_nopar
    inc  qword [rbx + Q_PIX]
    mov  [rbx + Q_LASTPAR], rax
    imul rax, rax, V_SZ
    lea  rsi, [rcx + ST_BIND + rax]
    mov  rax, [rsi]
    mov  [r12], rax
    mov  rax, [rsi + 8]
    mov  [r12 + 8], rax
    mov  rax, [rsi + 16]
    mov  [r12 + 16], rax
    jmp  .qv_next
.qv_nopar:
    pop  r12
    lea  rsi, [.q_e_param]
    mov  rdx, 0
    jmp  .q_fail
.qv_lit:
    cmp  rax, 2
    je   .qv_int
    cmp  rax, 3
    je   .qv_text
    lea  rdi, [.q_k_null]
    call .q_kw
    jne  .qv_bad
    mov  qword [r12], T_NULL
    jmp  .qv_next
.qv_int:
    mov  rsi, [rbx + Q_TOK]
    mov  rcx, [rbx + Q_TLEN]
    call .q_text_num
    cmp  eax, 1
    je   .qv_i64
    cmp  eax, 2
    jne  .qv_huge
    lea  rax, [r8 + T_DIG]              ; past 64 bits: the digits themselves
    mov  [r12], rax
    mov  [r12 + 8], rsi
    mov  [r12 + 16], rcx
    jmp  .qv_next
.qv_i64:
    mov  qword [r12], T_INT
    mov  [r12 + 8], rdx
    jmp  .qv_next
.qv_huge:
    pop  r12
    lea  rsi, [.q_e_huge]
    mov  rdx, 0
    jmp  .q_fail
.qv_text:
    mov  qword [r12], T_TEXT
    mov  rax, [rbx + Q_TOK]
    inc  rax
    mov  [r12 + 8], rax                 ; inside the quotes ('' not yet folded)
    mov  rax, [rbx + Q_TLEN]
    sub  rax, 2
    mov  [r12 + 16], rax
.qv_next:
    pop  r12
    jmp  .q_next
.qv_bad:
    pop  r12
    lea  rsi, [.q_e_value]
    mov  rdx, 0
    jmp  .q_fail

; .q_atoi  rsi = digits (optional -), rcx = n -> rax
.q_atoi:
    mov  rax, 0
    mov  r8d, 0
    test rcx, rcx
    jz   .ai_d
    cmp  byte [rsi], '-'
    jne  .ai_l
    mov  r8d, 1
    inc  rsi
    dec  rcx
.ai_l:
    test rcx, rcx
    jz   .ai_s
    movzx edx, byte [rsi]
    sub  edx, '0'
    imul rax, rax, 10
    add  rax, rdx
    inc  rsi
    dec  rcx
    jmp  .ai_l
.ai_s:
    test r8d, r8d
    jz   .ai_d
    neg  rax
.ai_d:
    ret

; .q_itoa  rax = signed -> rsi = text, rcx = length (in Q_TMP + 32)
.q_itoa:
    lea  rsi, [rbx + Q_TMP + 60]
    mov  r8, rax
    mov  r9, 10
    test rax, rax
    jns  .it_l
    neg  rax
.it_l:
    mov  edx, 0
    div  r9
    add  dl, '0'
    dec  rsi
    mov  [rsi], dl
    test rax, rax
    jnz  .it_l
    test r8, r8
    jns  .it_d
    dec  rsi
    mov  byte [rsi], '-'
.it_d:
    lea  rcx, [rbx + Q_TMP + 60]
    sub  rcx, rsi
    ret

; .q_text_num  rsi = text, rcx = n -> eax 0 not a plain integer (-?digits),
;   1 it fits in 64 bits: rdx = value,
;   2 past 64 bits, |v| < 2^4095: rsi = first significant digit, rcx = digits, r8d = 1 if negative
;   (beyond 2^4095: 0, as the C build). Uses rax rcx rdx rsi r8 r9 only.
.q_text_num:
    mov  r8d, 0
    test rcx, rcx
    jz   .tn_no
    cmp  byte [rsi], '-'
    jne  .tn_d
    mov  r8d, 1
    inc  rsi
    dec  rcx
    jz   .tn_no
.tn_d:
    mov  rdx, rsi
    mov  r9, rcx
.tn_l:
    movzx eax, byte [rdx]
    sub  eax, '0'
    cmp  eax, 9
    ja   .tn_no
    inc  rdx
    dec  r9
    jnz  .tn_l
.tn_z:                                  ; leading zeros off (one 0 stays)
    cmp  rcx, 1
    jbe  .tn_s
    cmp  byte [rsi], '0'
    jne  .tn_s
    inc  rsi
    dec  rcx
    jmp  .tn_z
.tn_s:
    cmp  rcx, 19
    ja   .tn_big
    mov  edx, 0                         ; u = 10u + d as two adds (lea), 19 digits fit unsigned
    mov  r9, rcx
    push rsi
.tn_a:
    movzx eax, byte [rsi]
    sub  eax, '0'
    lea  rdx, [rdx + rdx*4]
    lea  rdx, [rax + rdx*2]
    inc  rsi
    dec  r9
    jnz  .tn_a
    pop  rsi
    mov  rax, 0x7FFFFFFFFFFFFFFF        ; 2^63 - 1, or 2^63 when negative
    add  rax, r8
    cmp  rdx, rax
    ja   .tn_big
    test r8d, r8d
    jz   .tn_one
    neg  rdx
.tn_one:
    mov  eax, 1
    ret
.tn_big:
    cmp  rcx, 1233                      ; 2^4095 has 1233 digits
    jb   .tn_in
    ja   .tn_no
    push rsi
    push rdi
    push rcx
    lea  rdi, [.q_p4095]
    repe cmpsb                          ; below 2^4095 or not
    pop  rcx
    pop  rdi
    pop  rsi
    jae  .tn_no
.tn_in:
    mov  eax, 2
    ret
.tn_no:
    mov  eax, 0
    ret

; .q_text_int  rsi = text value (folded ''), rcx = n -> CF set and rax = int if it is -?digits that fit in 64 bits
.q_text_int:
    call .q_text_num
    cmp  eax, 1
    jne  .ti_no
    mov  rax, rdx
    stc
    ret
.ti_no:
    clc
    ret

; ── json being built ───────────────────────────────────────────────────────
; .jb_put  rbx = H, rsi = bytes, rcx = n
.jb_put:
    push r12
    push r13
    mov  r12, rsi
    mov  r13, rcx
    mov  rax, [rbx + Q_JLEN]
    add  rax, r13
    inc  rax
    cmp  rax, [rbx + Q_JCAP]
    jbe  .jp_fit
    add  rax, rax                       ; grow: twice what is needed
    add  rax, 256
    push rax
    push rax
    mov  rdi, rbx
    mov  rsi, rax
    call .hz_alloc
    pop  rcx
    pop  rcx
    test rax, rax
    jz   .jp_oom
    mov  [rbx + Q_JCAP], rcx
    mov  rdi, rax
    mov  rsi, [rbx + Q_JB]
    mov  rcx, [rbx + Q_JLEN]
    mov  [rbx + Q_JB], rax
    rep  movsb
.jp_fit:
    mov  rdi, [rbx + Q_JB]
    add  rdi, [rbx + Q_JLEN]
    mov  rsi, r12
    mov  rcx, r13
    rep  movsb
    add  [rbx + Q_JLEN], r13
    pop  r13
    pop  r12
    ret
.jp_oom:
    lea  rsi, [.q_e_full]
    mov  rdx, 0
    jmp  .q_fail
.jb_c:                                  ; al = one byte
    push rax
    mov  rsi, rsp
    mov  ecx, 1
    call .jb_put
    pop  rax
    ret

; .jb_jstr  rbx = H, rsi = text, rcx = n, edx = 1 if it holds '' pairs to fold
;   as a JSON string, escaped as the C build escapes it
.jb_jstr:
    push r12
    push r13
    push r14
    mov  r12, rsi
    mov  r13, rcx
    mov  r14d, edx
    mov  al, '"'
    call .jb_c
.js_l:
    test r13, r13
    jz   .js_d
    movzx eax, byte [r12]
    inc  r12
    dec  r13
    cmp  al, 0x27
    jne  .js_c
    test r14d, r14d
    jz   .js_c
    inc  r12                            ; '' -> '
    dec  r13
.js_c:
    cmp  al, '"'
    je   .js_esc
    cmp  al, '\'
    je   .js_esc
    cmp  al, 0x20
    jb   .js_ctl
    call .jb_c
    jmp  .js_l
.js_esc:
    push rax
    mov  al, '\'
    call .jb_c
    pop  rax
    call .jb_c
    jmp  .js_l
.js_ctl:
    push rax                            ; the character (.jb_c keeps no rcx)
    mov  al, '\'
    call .jb_c
    mov  ecx, [rsp]
    mov  al, 'n'
    cmp  ecx, 10
    je   .js_c1
    mov  al, 'r'
    cmp  ecx, 13
    je   .js_c1
    mov  al, 't'
    cmp  ecx, 9
    je   .js_c1
    mov  al, 'u'                        ; \u00XX
    call .jb_c
    mov  al, '0'
    call .jb_c
    mov  al, '0'
    call .jb_c
    mov  eax, [rsp]
    shr  eax, 4
    call .q_hexd
    call .jb_c
    mov  eax, [rsp]
    and  eax, 15
    call .q_hexd
.js_c1:
    pop  rcx
    call .jb_c
    jmp  .js_l
.js_d:
    mov  al, '"'
    call .jb_c
    pop  r14
    pop  r13
    pop  r12
    ret
.q_hexd:                                ; al = 0..15 -> hex digit
    add  al, '0'
    cmp  al, '9'
    jbe  .hd_r
    add  al, 39
.hd_r:
    ret

; .jb_val  rbx = H, rdi = value slot    a value as JSON
.jb_val:
    mov  rax, [rdi]
    cmp  rax, T_INT
    je   .jv_int
    cmp  rax, T_TEXT
    je   .jv_text
    cmp  rax, T_DIG
    jae  .jv_dig
    lea  rsi, [.q_k_nulll]
    mov  ecx, 4
    jmp  .jb_put
.jv_int:
    mov  rax, [rdi + 8]
    call .q_itoa
    jmp  .jb_put
.jv_text:
    mov  rsi, [rdi + 8]
    mov  rcx, [rdi + 16]
    mov  edx, 1
    jmp  .jb_jstr
.jv_dig:                                ; past 64 bits: [-]digits, exactly as the C build writes them
    push rdi
    cmp  rax, T_NDIG
    jne  .jv_dp
    mov  al, '-'
    call .jb_c
.jv_dp:
    pop  rdi
    mov  rsi, [rdi + 8]
    mov  rcx, [rdi + 16]
    jmp  .jb_put

; ── reading rows: one field of a flat JSON object ──────────────────────────
; .q_jfield  rdi = json, rsi = json length, rdx = name, rcx = name length
;   -> rax = the value's first byte (0 = no such field), rdx = its raw length
.q_jfield:
    push rbx
    push r12
    push r13
    push r14
    mov  r12, rdi
    lea  r13, [rdi + rsi]               ; end
    mov  r14, rdx
    mov  rbx, rcx
.jf_scan:
    cmp  r12, r13
    jae  .jf_none
    cmp  byte [r12], '"'
    je   .jf_key
    inc  r12
    jmp  .jf_scan
.jf_key:
    inc  r12                            ; a key: "name":
    mov  rsi, r12
.jf_ke:
    cmp  r12, r13
    jae  .jf_none
    mov  al, [r12]
    inc  r12
    cmp  al, '\'
    jne  .jf_kq
    inc  r12
    jmp  .jf_ke
.jf_kq:
    cmp  al, '"'
    jne  .jf_ke
    lea  rcx, [r12 - 1]
    sub  rcx, rsi                       ; key length
    inc  r12                            ; past ':'
    mov  rdi, r12                       ; the value
    call .q_jskip                       ; r12 -> past the value
    cmp  rcx, rbx
    jne  .jf_next
    push rdi
    mov  rdi, r14
    mov  rdx, rbx
.jf_cmp:
    test rdx, rdx
    jz   .jf_hit
    mov  al, [rsi]
    cmp  al, [rdi]
    jne  .jf_miss
    inc  rsi
    inc  rdi
    dec  rdx
    jmp  .jf_cmp
.jf_hit:
    pop  rax
    mov  rdx, r12
    sub  rdx, rax
    jmp  .jf_r
.jf_miss:
    pop  rdi
.jf_next:
    cmp  r12, r13                       ; past the ',' to the next key
    jae  .jf_none
    cmp  byte [r12], '"'
    je   .jf_key
    inc  r12
    jmp  .jf_next
.jf_none:
    mov  eax, 0
    mov  edx, 0
.jf_r:
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret
; .q_jskip  r12 = a value's start, r13 = end -> r12 past it (strings, numbers, words)
.q_jskip:
    cmp  r12, r13
    jae  .sk_r
    cmp  byte [r12], '"'
    jne  .sk_w
    inc  r12
.sk_s:
    cmp  r12, r13
    jae  .sk_r
    mov  al, [r12]
    inc  r12
    cmp  al, '\'
    jne  .sk_q
    inc  r12
    jmp  .sk_s
.sk_q:
    cmp  al, '"'
    jne  .sk_s
    ret
.sk_w:
    cmp  r12, r13
    jae  .sk_r
    mov  al, [r12]
    cmp  al, ','
    je   .sk_r
    cmp  al, '}'
    je   .sk_r
    inc  r12
    jmp  .sk_w
.sk_r:
    ret

; .q_outval  rdi = H, rsi = raw JSON value, rcx = length     as the shell shows it
;   (null: nothing; "text": the text; numbers: as they are)
.q_outval:
    push rbx
    push r12
    push r13
    mov  rbx, rdi
    mov  r12, rsi
    mov  r13, rcx
    test r13, r13
    jz   .ov_r
    cmp  byte [r12], 'n'
    je   .ov_r
    cmp  byte [r12], '"'
    je   .ov_str
    mov  rdi, rbx
    mov  rsi, r12
    mov  rcx, r13
    call .q_out
    jmp  .ov_r
.ov_str:
    inc  r12
    sub  r13, 2
.ov_l:
    test r13, r13
    jle  .ov_r
    movzx eax, byte [r12]
    inc  r12
    dec  r13
    cmp  al, '\'
    jne  .ov_c
    movzx eax, byte [r12]
    inc  r12
    dec  r13
    cmp  al, 'n'
    jne  .ov_e1
    mov  al, 10
.ov_e1:
    cmp  al, 'r'
    jne  .ov_e2
    mov  al, 13
.ov_e2:
    cmp  al, 't'
    jne  .ov_e3
    mov  al, 9
.ov_e3:
    cmp  al, 'u'
    jne  .ov_c
    mov  eax, 0                         ; \u00XX
    mov  ecx, 4
.ov_u:
    shl  eax, 4
    movzx edx, byte [r12]
    inc  r12
    dec  r13
    or   dl, 0x20
    sub  dl, '0'
    cmp  dl, 9
    jbe  .ov_ud
    sub  dl, 39
.ov_ud:
    or   al, dl
    dec  ecx
    jnz  .ov_u
.ov_c:
    mov  rdi, rbx
    call .q_outc
    jmp  .ov_l
.ov_r:
    pop  r13
    pop  r12
    pop  rbx
    ret

; ── schema ─────────────────────────────────────────────────────────────────
; .q_key  rbx = H, rsi = table, rcx = len, rdx = pk text, r8 = pk len -> rax = Q_KEY "t/pk"
.q_key:
    lea  rdi, [rbx + Q_KEY]
    rep  movsb
    mov  byte [rdi], '/'
    inc  rdi
    mov  rsi, rdx
    mov  rcx, r8
    cmp  rcx, 1000
    jbe  .qk_fit
    mov  ecx, 1000
.qk_fit:
    rep  movsb
    mov  byte [rdi], 0
    lea  rax, [rbx + Q_KEY]
    ret

; .q_schema  rbx = H, rsi = table, rcx = len -> eax 1 found (columns in Q_COLS) / 0
;   Parsed once: the table cache keeps each table's columns, checked against
;   its schema record (same JSON = same columns) on every statement.
.q_schema:
    push r12
    push r13
    push r14
    mov  qword [rbx + Q_CUR], 0
    mov  [rbx + Q_TNAME], rsi
    mov  [rbx + Q_TNLEN], rcx
    push rsi                            ; the name, NUL-terminated, for puts (type)
    push rcx
    lea  rdi, [rbx + Q_TZ]
    cmp  rcx, 31
    jbe  .sc_tz
    mov  ecx, 31
.sc_tz:
    rep  movsb
    mov  byte [rdi], 0
    pop  rcx
    pop  rsi
    mov  rdx, rsi
    mov  r8, rcx
    lea  rsi, [.q_s_schema]
    mov  ecx, 8
    call .q_key
    mov  rdi, rax
    call .hz_key_phi
    mov  rdi, rbx
    mov  rsi, rax
    call .hz_find
    test rax, rax
    jz   .sc_no
    cmp  byte [rax + R_DEL], 0
    jne  .sc_no
    mov  r12, rax                       ; the schema record
    mov  [rbx + Q_SREC], rax
    call .tc_find                       ; rax = entry or 0
    test rax, rax
    jz   .sc_parse
    mov  r14, rax
    mov  ecx, [r12 + R_JLEN]
    cmp  rcx, [r14 + E_JLEN]
    jne  .sc_parse
    mov  rsi, [r12 + R_JSON]
    mov  rdi, [r14 + E_JSON]
    repe cmpsb
    jne  .sc_parse
.sc_use:                                ; r14 = entry: its columns become the statement's
    lea  rsi, [r14 + E_COLS]
    lea  rdi, [rbx + Q_COLS]
    mov  ecx, 16 * C_SZ
    rep  movsb
    lea  rsi, [r14 + E_DEF]
    lea  rdi, [rbx + Q_DEF]
    mov  ecx, 16 * V_SZ
    rep  movsb
    mov  eax, [r14 + E_NCOL]
    mov  [rbx + Q_NCOL], eax
    mov  eax, [r14 + E_PK]
    mov  [rbx + Q_PK], eax
    mov  eax, [r14 + E_REFC]
    mov  [rbx + Q_REFC], eax
    mov  [rbx + Q_CUR], r14
    mov  eax, 1
    jmp  .sc_ret
.sc_parse:
    mov  rdi, [r12 + R_JSON]            ; {"name":..,"sql":"CREATE ..."}
    mov  esi, [r12 + R_JLEN]
    lea  rdx, [.q_s_sql]
    mov  ecx, 3
    call .q_jfield
    test rax, rax
    jz   .sc_no
    mov  r13, rax                       ; "..." (quoted)
    mov  r14, rdx
    lea  rsi, [r14 + 16]                ; its own buffer: the column names live there
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .sc_no
    mov  [rbx + Q_SCB], rax
    mov  rdi, rax
    lea  rsi, [r13 + 1]
    lea  rcx, [r14 - 2]
.sc_un:
    test rcx, rcx
    jle  .sc_und
    mov  al, [rsi]
    inc  rsi
    dec  rcx
    cmp  al, '\'
    jne  .sc_unc
    mov  al, [rsi]
    inc  rsi
    dec  rcx
    cmp  al, 'n'
    jne  .sc_u1
    mov  al, 10
.sc_u1:
    cmp  al, 't'
    jne  .sc_u2
    mov  al, 9
.sc_u2:
    cmp  al, 'r'
    jne  .sc_unc
    mov  al, 13
.sc_unc:
    mov  [rdi], al
    inc  rdi
    jmp  .sc_un
.sc_und:
    mov  byte [rdi], 0
    ; parse it in place of the statement, then come back
    push qword [rbx + Q_P]
    push qword [rbx + Q_TOK]
    push qword [rbx + Q_TLEN]
    push qword [rbx + Q_TTYP]
    push qword [rbx + Q_TNAME]
    push qword [rbx + Q_TNLEN]
    mov  rax, [rbx + Q_SCB]
    mov  [rbx + Q_P], rax
    call .q_next
    call .q_create_cols                 ; CREATE TABLE [IF NOT EXISTS] name ( ... )
    pop  qword [rbx + Q_TNLEN]
    pop  qword [rbx + Q_TNAME]
    pop  qword [rbx + Q_TTYP]
    pop  qword [rbx + Q_TLEN]
    pop  qword [rbx + Q_TOK]
    pop  qword [rbx + Q_P]
    ; keep it in the table cache
    call .tc_find
    test rax, rax
    jnz  .sc_have
    call .tc_slot
    test rax, rax
    jz   .sc_nocache
.sc_have:
    mov  r14, rax
    lea  rsi, [rbx + Q_TZ]
    mov  rdi, r14
    mov  ecx, 32
    rep  movsb
    mov  esi, [r12 + R_JLEN]            ; the JSON it was parsed from
    add  rsi, 16
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .sc_nocache0
    mov  [r14 + E_JSON], rax
    mov  rdi, rax
    mov  rsi, [r12 + R_JSON]
    mov  ecx, [r12 + R_JLEN]
    mov  [r14 + E_JLEN], rcx
    rep  movsb
    mov  rax, [rbx + Q_SCB]
    mov  [r14 + E_SQL], rax
    lea  rsi, [rbx + Q_COLS]
    lea  rdi, [r14 + E_COLS]
    mov  ecx, 16 * C_SZ
    rep  movsb
    lea  rsi, [rbx + Q_DEF]
    lea  rdi, [r14 + E_DEF]
    mov  ecx, 16 * V_SZ
    rep  movsb
    mov  eax, [rbx + Q_NCOL]
    mov  [r14 + E_NCOL], eax
    mov  eax, [rbx + Q_PK]
    mov  [r14 + E_PK], eax
    mov  eax, [rbx + Q_REFC]
    mov  [r14 + E_REFC], eax
    mov  qword [r14 + E_SNAP], 0        ; new columns: a new snapshot
    mov  [rbx + Q_CUR], r14
.sc_nocache:
    mov  eax, 1
    jmp  .sc_ret
.sc_nocache0:
    mov  byte [r14], 0                  ; half filled: not an entry
    mov  eax, 1
    jmp  .sc_ret
.sc_no:
    mov  eax, 0
.sc_ret:
    pop  r14
    pop  r13
    pop  r12
    ret

; .tc_find  rbx = H -> rax = the cache entry named Q_TZ, or 0
.tc_find:
    mov  rax, [rbx + Q_TC]
    test rax, rax
    jz   .tf_r
    mov  r8d, TC_MAX
.tf_l:
    mov  ecx, 0
.tf_c:
    mov  dl, [rax + rcx]
    cmp  dl, [rbx + Q_TZ + rcx]
    jne  .tf_n
    test dl, dl
    jz   .tf_hit
    inc  ecx
    cmp  ecx, 32
    jb   .tf_c
.tf_hit:
    cmp  byte [rax], 0
    je   .tf_n
    ret
.tf_n:
    add  rax, E_SIZE
    dec  r8d
    jnz  .tf_l
    mov  eax, 0
.tf_r:
    ret

; .tc_slot  rbx = H -> rax = an entry to fill (an empty one, else the next in turn), zeroed
.tc_slot:
    cmp  qword [rbx + Q_TC], 0
    jne  .ts_have
    mov  rdi, rbx
    mov  esi, TC_MAX * E_SIZE
    call .hz_alloc
    test rax, rax
    jz   .ts_r
    mov  [rbx + Q_TC], rax
    mov  rdi, rax
    mov  ecx, TC_MAX * E_SIZE
    mov  al, 0
    rep  stosb
.ts_have:
    mov  rax, [rbx + Q_TC]
    mov  ecx, TC_MAX
.ts_e:
    cmp  byte [rax], 0
    je   .ts_z
    add  rax, E_SIZE
    dec  ecx
    jnz  .ts_e
    mov  rax, [rbx + Q_TCN]             ; all taken: the next in turn
    inc  qword [rbx + Q_TCN]
    and  eax, TC_MAX - 1
    imul rax, rax, E_SIZE
    add  rax, [rbx + Q_TC]
.ts_z:
    push rax
    mov  rdi, rax
    mov  ecx, E_SIZE
    mov  al, 0
    rep  stosb
    pop  rax
.ts_r:
    ret

; ── column snapshots ───────────────────────────────────────────────────────
; .q_hash  rsi = bytes, rcx = n -> eax (32 bits, for the column snapshot; in memory only)
.q_hash:                                ; our own ladder: xor the byte in, scale (a, b) -> (a + b, a),
    push rdx                            ;  turn; then two add-rotate-xor folds (no multiply)
    push r8
    mov  eax, ecx
    mov  edx, 0x01234567
.qh_l:
    test rcx, rcx
    jz   .qh_f
    movzx r8d, byte [rsi]
    xor  eax, r8d
    lea  r8d, [rax + rdx]
    mov  edx, eax
    mov  eax, r8d
    rol  eax, 5
    inc  rsi
    dec  rcx
    jmp  .qh_l
.qh_f:
    mov  r8d, eax
    rol  r8d, 11
    xor  edx, r8d
    mov  r8d, edx
    rol  r8d, 7
    add  eax, r8d
    mov  r8d, eax
    rol  r8d, 17
    xor  edx, r8d
    add  eax, edx
    pop  r8
    pop  rdx
    ret

; .snap_sync  rbx = H, Q_CUR set -> rax = the table's snapshot, caught up with
;   every change since it was last read (from the store's change log), or 0
.snap_sync:
    push r12
    push r13
    push r14
    push r15
    mov  r12, [rbx + Q_CUR]
    cmp  qword [rbx + H_LOG], 0         ; the change log, from the first snapshot on
    jne  .ss_log
    mov  rdi, rbx
    mov  esi, LOGCAP * 8
    call .hz_alloc
    test rax, rax
    jz   .ss_fail
    mov  [rbx + H_LOG], rax
.ss_log:
    mov  r13, [r12 + E_SNAP]
    test r13, r13
    jz   .ss_build
    mov  rax, [r13 + S_TMOVE]
    cmp  rax, [rbx + H_TMOVE]
    jne  .ss_build
    mov  rax, [rbx + H_MUT]
    sub  rax, [r13 + S_MUT]
    cmp  rax, LOGCAP
    ja   .ss_build
    mov  rax, [r13 + S_DEAD]            ; mostly dead rows: start over, packed
    cmp  rax, 1024
    jb   .ss_catch
    shl  rax, 1
    cmp  rax, [r13 + S_N]
    ja   .ss_build
.ss_catch:
    mov  r14, [r13 + S_MUT]
.ss_cl:
    cmp  r14, [rbx + H_MUT]
    jae  .ss_done
    mov  rax, [rbx + H_LOG]
    mov  ecx, r14d
    and  ecx, LOGCAP - 1
    mov  rdi, [rax + rcx*8]
    call .snap_rec
    inc  r14
    jmp  .ss_cl
.ss_build:
    test r13, r13
    jnz  .ss_reuse
    mov  rdi, rbx
    mov  esi, S_SIZE
    call .hz_alloc
    test rax, rax
    jz   .ss_fail
    mov  r13, rax
    mov  rdi, rax
    mov  ecx, S_SIZE
    mov  al, 0
    rep  stosb
    mov  [r12 + E_SNAP], r13
.ss_reuse:
    mov  eax, [r12 + E_NCOL]
    cmp  rax, [r13 + S_NCOL]
    je   .ss_keep
    mov  [r13 + S_NCOL], rax            ; other columns: other arrays
    mov  qword [r13 + S_CAP], 0
.ss_keep:
    inc  dword [rbx + Q_SNAPG]          ; a new tag: rows of an older build no longer match
    mov  eax, [rbx + Q_SNAPG]
    mov  [r13 + S_TAG], eax
    mov  qword [r13 + S_N], 0
    mov  qword [r13 + S_DEAD], 0
    mov  qword [r13 + S_MAXK], 0
    mov  rax, [rbx + H_TMOVE]
    mov  [r13 + S_TMOVE], rax
    mov  r14d, 0                        ; every live record of the table
.ss_bl:
    cmp  r14d, [rbx + H_ICAP]
    jae  .ss_done
    mov  rax, [rbx + H_INDEX]
    mov  rcx, r14
    shl  rcx, 4
    mov  rdi, [rax + rcx + 8]
    inc  r14d
    test rdi, rdi
    jz   .ss_bl
    call .snap_rec
    jmp  .ss_bl
.ss_done:
    mov  rax, [rbx + H_MUT]
    mov  [r13 + S_MUT], rax
    mov  rax, r13
    jmp  .ss_r
.ss_fail:
    mov  eax, 0
.ss_r:
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    ret

; .rec_is_table  rbx = H, rdi = record -> ZF set when it is a live row of Q_TZ
.rec_is_table:
    cmp  byte [rdi + R_DEL], 0
    jne  .rt_r
    mov  ecx, 0
.rt_l:
    mov  al, [rdi + R_TYPE + rcx]
    cmp  al, [rbx + Q_TZ + rcx]
    jne  .rt_r
    test al, al
    jz   .rt_r
    inc  ecx
    cmp  ecx, 32
    jb   .rt_l
.rt_r:
    ret

; .snap_rec  rbx = H, r13 = snapshot, r12 = entry, rdi = a changed record
.snap_rec:
    push r15
    mov  r15, rdi
    mov  eax, [r15 + R_STAG]
    cmp  eax, [r13 + S_TAG]
    jne  .sn_new
    mov  rdi, r15                       ; a row of ours: still one?
    call .rec_is_table
    jne  .sn_kill
    mov  edx, [r15 + R_SROW]
    call .snap_decode
    jmp  .sn_r
.sn_kill:
    mov  dword [r15 + R_STAG], 0
    mov  edx, [r15 + R_SROW]
    mov  rax, [r13 + S_KEYS]
    shl  rdx, 4
    cmp  qword [rax + rdx + 8], 0
    je   .sn_r
    cmp  qword [rax + rdx + 8], 1       ; the largest number key may have gone
    jne  .sn_k1
    mov  rcx, [rax + rdx]
    cmp  rcx, [r13 + S_MAX]
    jne  .sn_k1
    mov  qword [r13 + S_MAXK], 0
.sn_k1:
    mov  qword [rax + rdx + 8], 0
    inc  qword [r13 + S_DEAD]
    jmp  .sn_r
.sn_new:
    mov  rdi, r15
    call .rec_is_table
    jne  .sn_r
    mov  rax, [r13 + S_N]               ; a new row
    cmp  rax, [r13 + S_CAP]
    jb   .sn_fit
    call .snap_grow
    test eax, eax
    jnz  .sn_r
.sn_fit:
    mov  rdx, [r13 + S_N]
    inc  qword [r13 + S_N]
    mov  rax, [r13 + S_RECS]
    mov  [rax + rdx*8], r15
    mov  eax, [r13 + S_TAG]
    mov  [r15 + R_STAG], eax
    mov  [r15 + R_SROW], edx
    call .snap_decode
.sn_r:
    pop  r15
    ret

; .snap_grow  rbx = H, r13 = snapshot -> eax 0 / -1    room for twice the rows
.snap_grow:
    push r12
    push r14
    push r15
    push rbp
    mov  r14, [r13 + S_CAP]
    lea  r15, [r14*2]
    cmp  r15, 256
    jae  .sg_n
    mov  r15d, 256
.sg_n:
    mov  rsi, r15                       ; records
    shl  rsi, 3
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .sg_fail
    mov  rdi, rax
    mov  rsi, [r13 + S_RECS]
    mov  rcx, [r13 + S_N]
    shl  rcx, 3
    mov  [r13 + S_RECS], rax
    rep  movsb
    mov  rsi, r15                       ; keys
    shl  rsi, 4
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .sg_fail
    mov  rdi, rax
    mov  rsi, [r13 + S_KEYS]
    mov  rcx, [r13 + S_N]
    shl  rcx, 4
    mov  [r13 + S_KEYS], rax
    rep  movsb
    mov  rsi, r15                       ; cells, column by column
    imul rsi, [r13 + S_NCOL]
    shl  rsi, 4
    add  rsi, 16
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .sg_fail
    mov  r12, [r13 + S_CELLS]
    mov  [r13 + S_CELLS], rax
    mov  ebp, 0
.sg_c:
    cmp  rbp, [r13 + S_NCOL]
    jae  .sg_d
    mov  rdi, rbp                       ; new: column at rbp * new cap
    imul rdi, r15
    shl  rdi, 4
    add  rdi, [r13 + S_CELLS]
    mov  rsi, rbp                       ; old: at rbp * old cap
    imul rsi, r14
    shl  rsi, 4
    add  rsi, r12
    mov  rcx, [r13 + S_N]
    shl  rcx, 4
    rep  movsb
    inc  rbp
    jmp  .sg_c
.sg_d:
    mov  [r13 + S_CAP], r15
    mov  eax, 0
    jmp  .sg_r
.sg_fail:
    mov  eax, -1
.sg_r:
    pop  rbp
    pop  r15
    pop  r14
    pop  r12
    ret

; .snap_decode  rbx = H, r13 = snapshot, r12 = entry, r15 = record, edx = row
;   the row's key (number or text) and every column's JSON value with its hash
.snap_decode:
    push r14
    push rbp
    push r12
    mov  ebp, edx
    mov  rdi, r15                       ; the key
    call .q_sortkey
    setc cl
    mov  rdx, rbp
    shl  rdx, 4
    add  rdx, [r13 + S_KEYS]
    test cl, cl
    jnz  .sd_text
    mov  [rdx], rax
    mov  qword [rdx + 8], 1
    cmp  qword [r13 + S_MAXK], 1
    jne  .sd_m2
    cmp  rax, [r13 + S_MAX]
    jle  .sd_cols
    mov  [r13 + S_MAX], rax
    jmp  .sd_cols
.sd_m2:
    cmp  qword [r13 + S_MAXK], 2        ; none so far: this one
    jne  .sd_cols
    mov  [r13 + S_MAX], rax
    mov  qword [r13 + S_MAXK], 1
    jmp  .sd_cols
.sd_text:
    mov  qword [rdx], 0
    mov  qword [rdx + 8], 2
.sd_cols:
    mov  r14d, 0
.sd_c:
    cmp  r14, [r13 + S_NCOL]
    jae  .sd_d
    imul rax, r14, C_SZ
    mov  rdx, [r12 + E_COLS + rax]
    mov  rcx, [r12 + E_COLS + rax + 8]
    mov  rdi, [r15 + R_JSON]
    mov  esi, [r15 + R_JLEN]
    call .q_jfield
    mov  r8, r14                        ; cell (column r14, row rbp)
    imul r8, [r13 + S_CAP]
    add  r8, rbp
    shl  r8, 4
    add  r8, [r13 + S_CELLS]
    mov  [r8], rax
    mov  [r8 + 8], edx
    mov  rsi, rax
    mov  ecx, edx
    call .q_hash
    mov  [r8 + 12], eax
    inc  r14
    jmp  .sd_c
.sd_d:
    pop  r12
    pop  rbp
    pop  r14
    ret

; .snap_max  rbx = H, r13 = snapshot -> CF clear and rax = the largest number key, CF set: none
.snap_max:
    cmp  qword [r13 + S_MAXK], 0
    jne  .sm_k
    mov  qword [r13 + S_MAXK], 2
    mov  rcx, 0
    mov  rdx, [r13 + S_KEYS]
.sm_l:
    cmp  rcx, [r13 + S_N]
    jae  .sm_k
    cmp  qword [rdx + 8], 1
    jne  .sm_n
    mov  rax, [rdx]
    cmp  qword [r13 + S_MAXK], 1
    jne  .sm_set
    cmp  rax, [r13 + S_MAX]
    jle  .sm_n
.sm_set:
    mov  [r13 + S_MAX], rax
    mov  qword [r13 + S_MAXK], 1
.sm_n:
    add  rdx, 16
    inc  rcx
    jmp  .sm_l
.sm_k:
    cmp  qword [r13 + S_MAXK], 1
    jne  .sm_none
    mov  rax, [r13 + S_MAX]
    clc
    ret
.sm_none:
    stc
    ret

; .snap_before  rbx = H, r13 = snapshot, edi = row a, esi = row b -> CF set if a sorts first
;   the same order as .q_before: numbers first by value, then bytes, shorter first
.snap_before:
    mov  rax, [r13 + S_KEYS]
    mov  r8, rdi
    shl  r8, 4
    mov  r9, rsi
    shl  r9, 4
    mov  rcx, [rax + r8 + 8]
    cmp  rcx, [rax + r9 + 8]
    jb   .sb_yes
    ja   .sb_no
    cmp  rcx, 1
    jne  .sb_bytes
    mov  rcx, [rax + r8]
    cmp  rcx, [rax + r9]
    jl   .sb_yes
    jg   .sb_no
.sb_bytes:
    push r12
    mov  rax, [r13 + S_RECS]
    mov  r8, [rax + rdi*8]
    mov  r9, [rax + rsi*8]
    mov  r10, [rbx + Q_TNLEN]
    inc  r10
    mov  rdi, [r8 + R_KEY]
    add  rdi, r10
    mov  edx, [r8 + R_KLEN]
    sub  rdx, r10
    mov  rsi, [r9 + R_KEY]
    add  rsi, r10
    mov  ecx, [r9 + R_KLEN]
    sub  rcx, r10
.sbt:
    test rdx, rdx
    jz   .sb_ashort
    test rcx, rcx
    jz   .sb_no1
    mov  al, [rdi]
    cmp  al, [rsi]
    jb   .sb_yes1
    ja   .sb_no1
    inc  rdi
    inc  rsi
    dec  rdx
    dec  rcx
    jmp  .sbt
.sb_ashort:
    test rcx, rcx
    jnz  .sb_yes1
.sb_no1:
    pop  r12
.sb_no:
    clc
    ret
.sb_yes1:
    pop  r12
.sb_yes:
    stc
    ret

; .snap_sort  rbx = H, r13 = snapshot, r10 = n    Q_RIX[0..n) in key order (shell sort)
.snap_sort:
    push r12
    push r14
    push r15
    push rbp
    push r10
    mov  r12, r10
    shr  r12, 1
.st_gap:
    test r12, r12
    jz   .st_end
    mov  r14, r12                       ; i
.st_i:
    cmp  r14, [rsp]
    jae  .st_ng
    mov  rax, [rbx + Q_RIX]
    mov  r15d, [rax + r14*4]
    mov  rbp, r14                       ; j
.st_j:
    cmp  rbp, r12
    jb   .st_put
    mov  rax, [rbx + Q_RIX]
    mov  rcx, rbp
    sub  rcx, r12
    mov  esi, [rax + rcx*4]
    mov  edi, r15d
    push rcx
    call .snap_before
    pop  rcx
    jnc  .st_put
    mov  rax, [rbx + Q_RIX]
    mov  edx, [rax + rcx*4]
    mov  [rax + rbp*4], edx
    mov  rbp, rcx
    jmp  .st_j
.st_put:
    mov  rax, [rbx + Q_RIX]
    mov  [rax + rbp*4], r15d
    inc  r14
    jmp  .st_i
.st_ng:
    shr  r12, 1
    jmp  .st_gap
.st_end:
    pop  r10
    pop  rbp
    pop  r15
    pop  r14
    pop  r12
    ret

; .snap_collect  rbx = H -> eax 1 done (Q_ROWS / Q_RN, rows in Q_RIX) / 0 no snapshot
;   every live row, or those whose WHERE column holds the value: compared by hash,
;   then by bytes, against the value written as JSON (as the row stores it)
.snap_collect:
    push r12
    push r13
    push r14
    push r15
    cmp  qword [rbx + Q_CUR], 0
    je   .sc0
    call .snap_sync
    test rax, rax
    jz   .sc0
    mov  r13, rax
    mov  r12, [rbx + Q_CUR]
    mov  rax, [r13 + S_N]               ; room for every row
    cmp  rax, [rbx + Q_RIXCAP]
    jbe  .scl_rix
    lea  rsi, [rax*8 + 64]
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .sc0
    mov  [rbx + Q_RIX], rax
    mov  rax, [r13 + S_N]
    lea  rax, [rax*2 + 16]
    mov  [rbx + Q_RIXCAP], rax
.scl_rix:
    mov  r10, 0                         ; kept
    mov  r11, [rbx + Q_RIX]
    mov  rdi, [r13 + S_KEYS]
    mov  r8, [r13 + S_N]
    movsxd rax, dword [rbx + Q_WCOL]
    cmp  rax, -1
    jne  .scl_w
    mov  rcx, 0
.scl_all:
    cmp  rcx, r8
    jae  .scl_kept
    cmp  qword [rdi + 8], 0
    je   .scl_an
    mov  [r11 + r10*4], ecx
    inc  r10
.scl_an:
    add  rdi, 16
    inc  rcx
    jmp  .scl_all
.scl_w:
    cmp  qword [rbx + Q_WVAL], T_NULL   ; col = NULL matches nothing
    je   .scl_kept
    push r8
    push rdi
    mov  qword [rbx + Q_JLEN], 0        ; the value as JSON, and its hash
    lea  rdi, [rbx + Q_WVAL]
    call .jb_val
    mov  rsi, [rbx + Q_JB]
    mov  rcx, [rbx + Q_JLEN]
    call .q_hash
    mov  r9d, eax
    pop  rdi
    pop  r8
    movsxd rax, dword [rbx + Q_WCOL]
    imul rax, [r13 + S_CAP]
    shl  rax, 4
    mov  r14, [r13 + S_CELLS]
    add  r14, rax                       ; the column's cells
    mov  r15, [rbx + Q_JLEN]
    mov  r10, 0
    mov  r11, [rbx + Q_RIX]
    mov  rcx, 0
.scl_l:
    cmp  rcx, r8
    jae  .scl_kept
    cmp  r9d, [r14 + 12]
    jne  .scl_n
    cmp  r15d, [r14 + 8]
    jne  .scl_n
    cmp  qword [rdi + 8], 0
    je   .scl_n
    push rcx
    push rdi
    mov  rsi, [r14]
    mov  rdi, [rbx + Q_JB]
    mov  rcx, r15
    repe cmpsb
    pop  rdi
    pop  rcx
    jne  .scl_n
    mov  [r11 + r10*4], ecx
    inc  r10
.scl_n:
    add  r14, 16
    add  rdi, 16
    inc  rcx
    jmp  .scl_l
.scl_kept:
    mov  [rbx + Q_RN], r10
    mov  [rbx + Q_SNAP], r13
    mov  byte [rbx + Q_RIXV], 1
    cmp  byte [rbx + Q_NOSORT], 0       ; COUNT(*): the number is all
    jne  .sc1
    call .snap_sort
    mov  rax, [rbx + Q_RN]              ; Q_ROWS: the records, in that order
    cmp  rax, [rbx + Q_RCAP]
    jbe  .scl_rows
    lea  rsi, [rax*8 + 64]
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .sc0
    mov  [rbx + Q_ROWS], rax
    mov  rax, [rbx + Q_RN]
    lea  rax, [rax + 8]
    mov  [rbx + Q_RCAP], rax
.scl_rows:
    mov  rcx, 0
    mov  rdx, [rbx + Q_RIX]
    mov  rsi, [r13 + S_RECS]
    mov  rdi, [rbx + Q_ROWS]
.scl_r:
    cmp  rcx, [rbx + Q_RN]
    jae  .sc1
    mov  eax, [rdx + rcx*4]
    mov  rax, [rsi + rax*8]
    mov  [rdi + rcx*8], rax
    inc  rcx
    jmp  .scl_r
.sc1:
    mov  eax, 1
    jmp  .scl_ret
.sc0:
    mov  byte [rbx + Q_RIXV], 0
    mov  qword [rbx + Q_RN], 0
    mov  eax, 0
.scl_ret:
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    ret

.q_need_table:                          ; rbx = H, rsi/rcx = name: its schema or an error
    push rsi
    push rcx
    call .q_schema
    pop  rcx
    pop  rdx
    test eax, eax
    jnz  .nt_r
    lea  rsi, [.q_e_notable]
    jmp  .q_fail
.nt_r:
    ret

; .q_create_cols  rbx = H, at CREATE: columns into Q_COLS (table name skipped)
.q_create_cols:
    push r12
    push r13
    lea  rdi, [.q_k_create]
    call .q_want
    lea  rdi, [.q_k_table]
    call .q_want
    lea  rdi, [.q_k_if]
    call .q_kw
    jne  .cc_name
    call .q_next
    lea  rdi, [.q_k_not]
    call .q_want
    lea  rdi, [.q_k_exists]
    call .q_want
.cc_name:
    call .q_name
    mov  al, '('
    call .q_wantm
    mov  dword [rbx + Q_NCOL], 0
    mov  dword [rbx + Q_PK], -1
    mov  dword [rbx + Q_REFC], -1
.cc_col:
    lea  rdi, [.q_k_primary]            ; PRIMARY KEY (col) as its own item
    call .q_kw
    jne  .cc_def
    call .q_next
    lea  rdi, [.q_k_key]
    call .q_want
    mov  al, '('
    call .q_wantm
    call .q_name
    call .q_colidx
    mov  [rbx + Q_PK], eax
    mov  al, ')'
    call .q_wantm
    jmp  .cc_sep
.cc_def:
    mov  r12d, [rbx + Q_NCOL]
    cmp  r12d, 16
    jae  .cc_many
    imul r13, r12, C_SZ
    lea  r13, [rbx + Q_COLS + r13]
    call .q_name
    mov  [r13], rsi
    mov  [r13 + 8], rcx
    mov  qword [r13 + 16], 0
    mov  qword [r13 + 24], 0
    mov  qword [r13 + 32], 0
    imul rax, r12, V_SZ                 ; no default
    mov  qword [rbx + Q_DEF + rax], T_NONE
    inc  dword [rbx + Q_NCOL]
    mov  ecx, 0                         ; first word after the name: the type
.cc_words:
    mov  al, ','
    call .q_mark
    je   .cc_sep
    mov  al, ')'
    call .q_mark
    je   .cc_sep
    cmp  qword [rbx + Q_TTYP], 0
    je   .cc_eof
    lea  rdi, [.q_k_primary]
    call .q_kw
    jne  .cc_w1
    mov  [rbx + Q_PK], r12d
    jmp  .cc_wn
.cc_w1:
    lea  rdi, [.q_k_not]
    call .q_kw
    jne  .cc_w2
    call .q_next
    lea  rdi, [.q_k_null]
    call .q_want
    or   qword [r13 + 16], 2            ; NOT NULL
    jmp  .cc_words
.cc_w2:
    lea  rdi, [.q_k_default]
    call .q_kw
    jne  .cc_w3
    call .q_next
    imul rdi, r12, V_SZ
    lea  rdi, [rbx + Q_DEF + rdi]
    call .q_value
    jmp  .cc_words
.cc_w3:
    lea  rdi, [.q_k_references]
    call .q_kw
    jne  .cc_w4
    call .q_next
    call .q_name
    mov  [r13 + 24], rsi
    mov  [r13 + 32], rcx
    mov  [rbx + Q_REFC], r12d
    mov  al, '('                        ; REFERENCES u(col): the column is u's key
    call .q_mark
    jne  .cc_words
    call .q_next
    call .q_name
    mov  al, ')'
    call .q_wantm
    jmp  .cc_words
.cc_w4:
    cmp  qword [rbx + Q_TTYP], 1        ; a type word holding INT: integer affinity
    jne  .cc_wn
    mov  rsi, [rbx + Q_TOK]
    mov  rcx, [rbx + Q_TLEN]
.cc_int:
    cmp  rcx, 3
    jb   .cc_wn
    mov  eax, [rsi]
    or   eax, 0x202020
    and  eax, 0xFFFFFF
    cmp  eax, 'int'
    je   .cc_isint
    inc  rsi
    dec  rcx
    jmp  .cc_int
.cc_isint:
    or   qword [r13 + 16], 1
.cc_wn:
    call .q_next
    jmp  .cc_words
.cc_sep:
    mov  al, ','
    call .q_mark
    jne  .cc_close
    call .q_next
    jmp  .cc_col
.cc_close:
    mov  al, ')'
    call .q_wantm
    pop  r13
    pop  r12
    ret
.cc_many:
    lea  rsi, [.q_e_many]
    mov  rdx, 0
    jmp  .q_fail
.cc_eof:
    lea  rsi, [.q_e_eof]
    mov  rdx, 0
    jmp  .q_fail

; .q_colidx  rbx = H, rsi/rcx = name -> eax = column (error if none)
.q_colidx:
    push r12
    mov  r12d, 0
.ci_l:
    cmp  r12d, [rbx + Q_NCOL]
    jae  .ci_no
    imul rax, r12, C_SZ
    mov  rdi, [rbx + Q_COLS + rax]
    mov  rdx, [rbx + Q_COLS + rax + 8]
    push rsi
    push rcx
    call .q_eq
    pop  rcx
    pop  rsi
    je   .ci_hit
    inc  r12d
    jmp  .ci_l
.ci_hit:
    mov  eax, r12d
    pop  r12
    ret
.ci_no:
    pop  r12
    mov  rdx, rsi
    lea  rsi, [.q_e_nocol]
    jmp  .q_fail

; ── the row a statement names ──────────────────────────────────────────────
; .q_where  rbx = H     [WHERE col = v] -> Q_WCOL / Q_WVAL
.q_where:
    mov  dword [rbx + Q_WCOL], -1
    mov  qword [rbx + Q_WPAR], -1
    lea  rdi, [.q_k_where]
    call .q_kw
    jne  .wh_r
    call .q_next
    call .q_name
    call .q_colidx
    mov  [rbx + Q_WCOL], eax
    mov  al, '='
    call .q_wantm
    mov  qword [rbx + Q_LASTPAR], -1
    lea  rdi, [rbx + Q_WVAL]
    call .q_value
    mov  rax, [rbx + Q_LASTPAR]
    mov  [rbx + Q_WPAR], rax
    mov  eax, [rbx + Q_WCOL]            ; an INTEGER column: the value takes its affinity (as in C)
    cmp  eax, -1
    je   .wh_r
    imul rax, rax, C_SZ
    test qword [rbx + Q_COLS + rax + 16], 1
    jz   .wh_r
    lea  rdi, [rbx + Q_WVAL]
    call .q_aff_int
.wh_r:
    ret

; .q_aff_int  rdi = value slot     'text' that is -?digits becomes the number (T_INT or the digits)
.q_aff_int:
    cmp  qword [rdi], T_TEXT
    jne  .ai1_r
    mov  rsi, [rdi + 8]
    mov  rcx, [rdi + 16]
    push rdi
    call .q_text_num
    pop  rdi
    cmp  eax, 1
    je   .ai1_i
    cmp  eax, 2
    jne  .ai1_r
    lea  rax, [r8 + T_DIG]
    mov  [rdi], rax
    mov  [rdi + 8], rsi
    mov  [rdi + 16], rcx
    ret
.ai1_i:
    mov  qword [rdi], T_INT
    mov  [rdi + 8], rdx
.ai1_r:
    ret

; .q_pktext  rbx = H, rdi = value slot -> rsi/rcx = the key's text (error for NULL)
.q_pktext:
    mov  rax, [rdi]
    cmp  rax, T_INT
    je   .pt_int
    cmp  rax, T_DIG
    jae  .pt_dig
    cmp  rax, T_TEXT
    jne  .pt_null
    mov  rsi, [rdi + 8]                 ; fold '' into Q_PKB (longer than 1090: counted, not kept;
    mov  rcx, [rdi + 16]                ;  such a key is refused as too long anyway)
    lea  rdx, [rbx + Q_PKB]
    mov  r8, rdx
.pt_f:
    test rcx, rcx
    jz   .pt_fd
    mov  al, [rsi]
    lea  r9, [r8 + 1090]
    cmp  rdx, r9
    jae  .pt_skip
    mov  [rdx], al
.pt_skip:
    inc  rsi
    inc  rdx
    dec  rcx
    cmp  al, 0x27
    jne  .pt_f
    inc  rsi
    dec  rcx
    jmp  .pt_f
.pt_fd:
    mov  rsi, r8
    mov  rcx, rdx
    sub  rcx, r8
    ret
.pt_int:
    mov  rax, [rdi + 8]
    jmp  .q_itoa
.pt_dig:                                ; past 64 bits: the digits ('-' first into Q_PKB)
    mov  rsi, [rdi + 8]
    mov  rcx, [rdi + 16]
    cmp  rax, T_NDIG
    jne  .pt_dr
    push rdi
    push rcx
    lea  rdi, [rbx + Q_PKB]
    mov  byte [rdi], '-'
    inc  rdi
    cmp  rcx, 1089                      ; longer: counted, not kept (refused as too long)
    jbe  .pt_dc
    mov  ecx, 1089
.pt_dc:
    rep  movsb
    pop  rcx
    pop  rdi
    inc  rcx
    lea  rsi, [rbx + Q_PKB]
.pt_dr:
    ret
.pt_null:
    mov  esi, 0
    mov  ecx, 0
    ret

; .q_collect  rbx = H     every live row of the table into Q_ROWS (then WHERE, then key order)
.q_collect:
    push r12
    mov  qword [rbx + Q_RN], 0
    mov  byte [rbx + Q_RIXV], 0
    mov  byte [rbx + Q_COLLPK], 0
    ; WHERE on the primary key: one probe
    mov  eax, [rbx + Q_WCOL]
    cmp  eax, -1
    je   .co_scan
    cmp  eax, [rbx + Q_PK]
    jne  .co_scan
    mov  byte [rbx + Q_COLLPK], 1
    lea  rdi, [rbx + Q_WVAL]
    call .q_pktext
    test rsi, rsi
    jz   .co_done
    mov  rdx, rsi
    mov  r8, rcx
    mov  rsi, [rbx + Q_TNAME]
    mov  rcx, [rbx + Q_TNLEN]
    call .q_key
    mov  rdi, rax
    call .hz_key_phi
    mov  rdi, rbx
    mov  rsi, rax
    call .hz_find
    test rax, rax
    jz   .co_done
    cmp  byte [rax + R_DEL], 0
    jne  .co_done
    mov  rdi, rax
    mov  rsi, rbx
    call .q_take
    jmp  .co_done
.co_scan:
    call .snap_collect                  ; the table's column snapshot
    test eax, eax
    jnz  .co_done
    ; no snapshot (a table with no CREATE TABLE): every record of the type
    lea  rdi, [rbx + Q_TMP]
    mov  rsi, [rbx + Q_TNAME]
    mov  rcx, [rbx + Q_TNLEN]
    cmp  rcx, 31
    jbe  .co_tn
    mov  ecx, 31
.co_tn:
    rep  movsb
    mov  byte [rdi], 0
    mov  rdi, rbx
    lea  rsi, [rbx + Q_TMP]
    lea  rdx, [.q_take]
    mov  rcx, rbx
    call .hz_each
    cmp  dword [rbx + Q_WCOL], -1
    je   .co_sort
    ; keep the rows whose column equals the value (as JSON text)
    mov  qword [rbx + Q_JLEN], 0
    lea  rdi, [rbx + Q_WVAL]
    call .jb_val
    mov  r12, 0
    mov  r8, 0                          ; kept
.co_f:
    cmp  r12, [rbx + Q_RN]
    jae  .co_fd
    mov  rax, [rbx + Q_ROWS]
    mov  r9, [rax + r12*8]
    push r8
    push r9
    mov  rdi, [r9 + R_JSON]
    mov  esi, [r9 + R_JLEN]
    mov  eax, [rbx + Q_WCOL]
    imul rax, rax, C_SZ
    mov  rdx, [rbx + Q_COLS + rax]
    mov  rcx, [rbx + Q_COLS + rax + 8]
    call .q_jfield
    pop  r9
    pop  r8
    cmp  qword [rbx + Q_WVAL], T_NULL   ; col = NULL never matches (SQL)
    je   .co_fn
    test rax, rax
    jz   .co_fn
    cmp  rdx, [rbx + Q_JLEN]
    jne  .co_fn
    mov  rsi, rax
    mov  rdi, [rbx + Q_JB]
    mov  rcx, rdx
    repe cmpsb
    jne  .co_fn
    mov  rax, [rbx + Q_ROWS]
    mov  [rax + r8*8], r9
    inc  r8
.co_fn:
    inc  r12
    jmp  .co_f
.co_fd:
    mov  [rbx + Q_RN], r8
.co_sort:
    cmp  byte [rbx + Q_NOSORT], 0
    jne  .co_done
    call .q_sort
.co_done:
    pop  r12
    ret

; .q_take  rdi = record, rsi = H      (an hz_each callback: System V)
.q_take:
    push rbx
    push r12
    sub  rsp, 8
    mov  rbx, rsi
    mov  r12, rdi
    mov  rax, [rbx + Q_RN]
    cmp  rax, [rbx + Q_RCAP]
    jb   .tk_fit
    lea  rsi, [rax*8 + 64]
    shl  rsi, 1
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .tk_r
    mov  rdi, rax
    mov  rsi, [rbx + Q_ROWS]
    mov  rcx, [rbx + Q_RN]
    shl  rcx, 3
    mov  [rbx + Q_ROWS], rax
    rep  movsb
    mov  rax, [rbx + Q_RN]
    lea  rax, [rax*2 + 16]
    mov  [rbx + Q_RCAP], rax
.tk_fit:
    mov  rax, [rbx + Q_ROWS]
    mov  rcx, [rbx + Q_RN]
    mov  [rax + rcx*8], r12
    inc  qword [rbx + Q_RN]
.tk_r:
    add  rsp, 8
    pop  r12
    pop  rbx
    ret

; .q_sortkey  rbx = H, rdi = record -> rax = number (CF clear) or rsi/rcx = text (CF set)
;   the key after "table/": a number when the key is a number
.q_sortkey:
    mov  rsi, [rdi + R_KEY]
    mov  ecx, [rdi + R_KLEN]
    mov  rax, [rbx + Q_TNLEN]
    inc  rax
    add  rsi, rax
    sub  rcx, rax
    push rsi
    push rcx
    call .q_text_int
    pop  rcx
    pop  rsi
    jc   .sk_num
    stc
    ret
.sk_num:
    clc
    ret

; .q_before  rbx = H, rdi = record a, rsi = record b -> CF set if a sorts before b
;   numbers before text, numbers by value, text by bytes
.q_before:
    push r12
    push r13
    push r14
    push r15
    push rbp
    mov  r12, rsi
    call .q_sortkey                     ; a: rsi/rcx its key text, rax its number, CF text
    mov  r13, rsi
    mov  r14, rcx
    mov  rbp, rax
    setc r15b
    mov  rdi, r12
    call .q_sortkey                     ; b
    setc dl
    cmp  r15b, dl
    jb   .bf_yes                        ; number before text
    ja   .bf_no
    test r15b, r15b
    jnz  .bf_bytes
    cmp  rbp, rax                       ; numbers by value
    jl   .bf_yes
    jg   .bf_no
.bf_bytes:                              ; then bytes, shorter first
    mov  rdi, r13
    mov  rdx, r14
.bf_t:
    test rdx, rdx
    jz   .bf_ashort
    test rcx, rcx
    jz   .bf_no
    mov  al, [rdi]
    cmp  al, [rsi]
    jb   .bf_yes
    ja   .bf_no
    inc  rdi
    inc  rsi
    dec  rdx
    dec  rcx
    jmp  .bf_t
.bf_ashort:
    test rcx, rcx
    jnz  .bf_yes
.bf_no:
    pop  rbp
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    clc
    ret
.bf_yes:
    pop  rbp
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    stc
    ret

; .q_sort  rbx = H     Q_ROWS by key (shell sort, gaps n/2, n/4, ...)
.q_sort:
    push r12
    push r13
    push r14
    push r15
    push rbp
    mov  r12, [rbx + Q_RN]
    shr  r12, 1                         ; gap
.so_gap:
    test r12, r12
    jz   .so_d
    mov  r13, r12                       ; i
.so_i:
    cmp  r13, [rbx + Q_RN]
    jae  .so_ng
    mov  rax, [rbx + Q_ROWS]
    mov  r15, [rax + r13*8]             ; the row being placed
    mov  r14, r13                       ; j
.so_j:
    cmp  r14, r12
    jb   .so_put
    mov  rax, [rbx + Q_ROWS]
    mov  rbp, r14
    sub  rbp, r12
    mov  rdi, r15
    mov  rsi, [rax + rbp*8]
    call .q_before
    jnc  .so_put
    mov  rax, [rbx + Q_ROWS]
    mov  rcx, [rax + rbp*8]
    mov  [rax + r14*8], rcx
    mov  r14, rbp
    jmp  .so_j
.so_put:
    mov  rax, [rbx + Q_ROWS]
    mov  [rax + r14*8], r15
    inc  r13
    jmp  .so_i
.so_ng:
    shr  r12, 1
    jmp  .so_gap
.so_d:
    pop  rbp
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    ret

; ── statements ─────────────────────────────────────────────────────────────

; CREATE TABLE
.st_create:
    mov  rax, [rbx + Q_TOK]
    mov  [rbx + Q_STMT], rax
    mov  rax, [rbx + Q_P]               ; look ahead for the name and IF NOT EXISTS
    push rax
    call .q_next
    lea  rdi, [.q_k_table]
    call .q_want
    mov  r13d, 0
    lea  rdi, [.q_k_if]
    call .q_kw
    jne  .cr_nm
    mov  r13d, 1
    call .q_next
    lea  rdi, [.q_k_not]
    call .q_want
    lea  rdi, [.q_k_exists]
    call .q_want
.cr_nm:
    call .q_name
    mov  r14, rsi
    mov  r15, rcx
    pop  rax
    cmp  r15, 31
    ja   .cr_long
    mov  rsi, r14
    mov  rcx, r15
    call .q_schema
    test eax, eax
    jz   .cr_new
    test r13d, r13d
    jnz  .cr_skip
    mov  rdx, r14
    lea  rsi, [.q_e_exists]
    mov  rcx, r15
    jmp  .q_fail
.cr_skip:                               ; IF NOT EXISTS and it does: the rest is not read
    cmp  qword [rbx + Q_TTYP], 0
    je   .st_done
    call .q_next
    jmp  .cr_skip
.cr_new:
    mov  rax, [rbx + Q_STMT]            ; parse the whole text (columns, keys)
    mov  [rbx + Q_P], rax
    call .q_next
    call .q_create_cols
    mov  r12, [rbx + Q_TOK]             ; the text: CREATE ... up to ';' or the end, trimmed
.cr_trim:
    cmp  r12, [rbx + Q_STMT]
    jbe  .cr_t
    movzx eax, byte [r12 - 1]
    cmp  al, ' '
    je   .cr_td
    cmp  al, 9
    je   .cr_td
    cmp  al, 10
    je   .cr_td
    cmp  al, 13
    je   .cr_td
    jmp  .cr_t
.cr_td:
    dec  r12
    jmp  .cr_trim
.cr_t:
    mov  qword [rbx + Q_JLEN], 0        ; {"name":"t","sql":"..."}
    lea  rsi, [.q_s_jname]
    mov  ecx, 8
    call .jb_put
    mov  rsi, r14
    mov  rcx, r15
    mov  edx, 0
    call .jb_jstr
    lea  rsi, [.q_s_jsql]
    mov  ecx, 7
    call .jb_put
    mov  rsi, [rbx + Q_STMT]
    mov  rcx, r12
    sub  rcx, rsi
    mov  edx, 0
    call .jb_jstr
    mov  al, '}'
    call .jb_c
    lea  rsi, [.q_s_schema]
    mov  ecx, 8
    mov  rdx, r14
    mov  r8, r15
    call .q_key
    mov  r12, rax
    call .q_begin
    mov  rdi, rbx
    mov  rsi, r12
    lea  rdx, [.q_s_schema]
    mov  ecx, 0
    mov  r8, [rbx + Q_JB]
    mov  r9, [rbx + Q_JLEN]
    call .hz_put
    call .q_end
    jmp  .st_done
.cr_long:
    lea  rsi, [.q_e_long]
    mov  rdx, 0
    jmp  .q_fail

; DROP TABLE
.st_drop:
    call .q_next
    lea  rdi, [.q_k_table]
    call .q_want
    mov  r13d, 0
    lea  rdi, [.q_k_if]
    call .q_kw
    jne  .dr_nm
    mov  r13d, 1
    call .q_next
    lea  rdi, [.q_k_exists]
    call .q_want
.dr_nm:
    call .q_name
    mov  r14, rsi
    mov  r15, rcx
    call .q_schema
    test eax, eax
    jnz  .dr_go
    test r13d, r13d
    jnz  .st_done
    mov  rdx, r14
    mov  rcx, r15
    lea  rsi, [.q_e_notable]
    jmp  .q_fail
.dr_go:
    mov  dword [rbx + Q_WCOL], -1
    call .q_collect
    call .q_begin
    call .q_del_rows
    lea  rsi, [.q_s_schema]
    mov  ecx, 8
    mov  rdx, r14
    mov  r8, r15
    call .q_key
    mov  rdi, rbx
    mov  rsi, rax
    call .hz_del
    call .q_end
    jmp  .st_done

.q_del_rows:                            ; every collected row gets its tombstone
    push r12
    mov  r12, 0
.dl_l:
    cmp  r12, [rbx + Q_RN]
    jae  .dl_d
    mov  rax, [rbx + Q_ROWS]
    mov  rax, [rax + r12*8]
    mov  rdi, rbx
    mov  rsi, [rax + R_KEY]
    call .hz_del
    inc  r12
    jmp  .dl_l
.dl_d:
    pop  r12
    ret

; a statement is one sign (inside BEGIN ... COMMIT, the COMMIT is)
.q_begin:
    mov  rdi, rbx
    jmp  .hz_begin
.q_end:
    mov  rdi, rbx
    call .hz_end
    cmp  eax, ERR_SEAL
    je   .qe_seal
    test eax, eax
    jnz  .qe_fail
    ret
.qe_seal:
    lea  rsi, [.q_e_sealed]
    mov  rdx, 0
    jmp  .q_fail
.qe_fail:
    lea  rsi, [.q_e_write]
    mov  rdx, 0
    jmp  .q_fail

; INSERT [OR REPLACE | OR IGNORE] INTO t [(cols)] VALUES (...), ...
.st_insert:
    call .q_next
    mov  qword [rbx + Q_CONF], 0
    lea  rdi, [.q_k_or]
    call .q_kw
    jne  .in_into
    call .q_next
    mov  qword [rbx + Q_CONF], 1
    lea  rdi, [.q_k_replace]
    call .q_kw
    je   .in_conf
    mov  qword [rbx + Q_CONF], 2
    lea  rdi, [.q_k_ignore]
    call .q_kw
    jne  .in_orbad
.in_conf:
    call .q_next
.in_into:
    lea  rdi, [.q_k_into]
    call .q_want
    call .q_name
    call .q_need_table
    ; the column list: Q_SELC holds the order values come in
    mov  al, '('
    call .q_mark
    jne  .in_all
    call .q_next
    mov  r12d, 0
.in_cl:
    cmp  r12d, 16
    jae  .in_many
    call .q_name
    call .q_colidx
    mov  [rbx + Q_SELC + r12*4], eax
    inc  r12d
    mov  al, ','
    call .q_mark
    jne  .in_cle
    call .q_next
    jmp  .in_cl
.in_cle:
    mov  [rbx + Q_SELN], r12d
    mov  al, ')'
    call .q_wantm
    jmp  .in_vals
.in_all:
    mov  eax, [rbx + Q_NCOL]
    mov  [rbx + Q_SELN], eax
    mov  ecx, 0
.in_al:
    cmp  ecx, eax
    jae  .in_vals
    mov  [rbx + Q_SELC + rcx*4], ecx
    inc  ecx
    jmp  .in_al
.in_vals:
    lea  rdi, [.q_k_values]
    call .q_kw
    jne  .in_novals
    mov  rax, [rbx + Q_P]               ; just past VALUES: both passes start here
    mov  [rbx + Q_STMT], rax
    mov  qword [rbx + Q_RID0], 0
    mov  byte [rbx + Q_RID0K], 0
    mov  rax, [rbx + Q_PIX]
    mov  [rbx + Q_PIX0], rax
    mov  dword [rbx + Q_NPH], 0
    mov  r15d, 0                        ; pass 0 checks every row, pass 1 writes them
.in_pass:
    mov  rax, [rbx + Q_STMT]
    mov  [rbx + Q_P], rax
    mov  rax, [rbx + Q_PIX0]
    mov  [rbx + Q_PIX], rax
    mov  rax, [rbx + Q_RID0]
    mov  [rbx + Q_RID], rax
    mov  al, [rbx + Q_RID0K]
    mov  [rbx + Q_RIDK], al
    call .q_next
    cmp  r15d, 1
    jne  .in_row
    call .q_begin
.in_row:
    call .q_defaults
    mov  al, '('
    call .q_wantm
    mov  r12d, 0
.in_v:
    cmp  r12d, [rbx + Q_SELN]
    jae  .in_vd
    test r12d, r12d
    jz   .in_v1
    mov  al, ','
    call .q_mark
    jne  .in_count
    call .q_next
.in_v1:
    mov  eax, [rbx + Q_SELC + r12*4]
    imul rdi, rax, V_SZ
    lea  rdi, [rbx + Q_VALS + rdi]
    call .q_value
    inc  r12d
    jmp  .in_v
.in_vd:
    mov  al, ')'
    call .q_mark
    jne  .in_count
    call .q_next
    call .q_row                         ; r15d = pass
    mov  al, ','
    call .q_mark
    jne  .in_end
    call .q_next
    jmp  .in_row
.in_end:
    cmp  r15d, 0
    jne  .in_done
    mov  rax, [rbx + Q_RID]             ; the rowids pass 0 handed out start pass 1 again
    mov  r15d, 1
    jmp  .in_pass
.in_done:
    call .q_end
    jmp  .st_done
.in_count:
    lea  rsi, [.q_e_count]
    mov  rdx, 0
    jmp  .q_fail
.in_many:
    lea  rsi, [.q_e_many]
    mov  rdx, 0
    jmp  .q_fail
.in_novals:
    lea  rsi, [.q_e_expected]
    lea  rdx, [.q_k_values]
    mov  rcx, -1
    jmp  .q_fail
.in_orbad:
    lea  rsi, [.q_e_expected]
    lea  rdx, [.q_k_replace]
    mov  rcx, -1
    jmp  .q_fail

; .q_defaults  rbx = H    Q_VALS <- each column's DEFAULT (or absent)
.q_defaults:
    lea  rdi, [rbx + Q_VALS]
    lea  rsi, [rbx + Q_DEF]
    mov  ecx, 16 * V_SZ
    rep  movsb
    ret

; .q_affinity  rbx = H     INTEGER columns take text that is a plain integer as a number
.q_affinity:
    push r12
    mov  r12d, 0
.af_l:
    cmp  r12d, [rbx + Q_NCOL]
    jae  .af_d
    imul rax, r12, C_SZ
    test qword [rbx + Q_COLS + rax + 16], 1
    jz   .af_n
    imul rdi, r12, V_SZ
    lea  rdi, [rbx + Q_VALS + rdi]
    cmp  qword [rdi], T_TEXT
    jne  .af_n
    mov  rsi, [rdi + 8]
    mov  rcx, [rdi + 16]
    push rdi
    call .q_text_num
    pop  rdi
    cmp  eax, 1
    je   .af_i
    cmp  eax, 2
    jne  .af_n
    lea  rax, [r8 + T_DIG]              ; past 64 bits: the digits, exact
    mov  [rdi], rax
    mov  [rdi + 8], rsi
    mov  [rdi + 16], rcx
    jmp  .af_n
.af_i:
    mov  qword [rdi], T_INT
    mov  [rdi + 8], rdx
.af_n:
    inc  r12d
    jmp  .af_l
.af_d:
    pop  r12
    ret

; .q_notnull  rbx = H     NOT NULL columns must have a value
.q_notnull:
    mov  ecx, 0
.nn_l:
    cmp  ecx, [rbx + Q_NCOL]
    jae  .nn_d
    imul rax, rcx, C_SZ
    test qword [rbx + Q_COLS + rax + 16], 2
    jz   .nn_n
    imul rdx, rcx, V_SZ
    cmp  qword [rbx + Q_VALS + rdx], T_NULL
    jbe  .nn_fail
.nn_n:
    inc  ecx
    jmp  .nn_l
.nn_d:
    ret
.nn_fail:
    mov  rdx, [rbx + Q_COLS + rax]      ; "NOT NULL constraint failed: t.c"
    mov  rcx, [rbx + Q_COLS + rax + 8]
    lea  rsi, [.q_e_notnull]
    jmp  .q_fail_tc

; .q_fail_tc  rsi = message, rdx/rcx = column: fails with "table.column" as its detail
.q_fail_tc:
    push rsi
    mov  r8, rdx
    mov  r9, rcx
    lea  rdi, [rbx + Q_PKB]
    mov  rsi, [rbx + Q_TNAME]
    mov  rcx, [rbx + Q_TNLEN]
    rep  movsb
    mov  byte [rdi], '.'
    inc  rdi
    mov  rsi, r8
    mov  rcx, r9
    cmp  rcx, 512
    jbe  .ft_c
    mov  ecx, 512
.ft_c:
    rep  movsb
    lea  rdx, [rbx + Q_PKB]
    mov  rcx, rdi
    sub  rcx, rdx
    pop  rsi
    jmp  .q_fail

; .q_next_rowid  rbx = H -> rax    one more than the largest number key of the table
.q_next_rowid:
    mov  rax, [rbx + Q_RID]
    cmp  byte [rbx + Q_RIDK], 0
    jne  .nr_have
    push r12
    push r13
    cmp  qword [rbx + Q_CUR], 0         ; the snapshot keeps the largest number key
    je   .nr_scan
    call .snap_sync
    test rax, rax
    jz   .nr_scan
    mov  r13, rax
    call .snap_max
    mov  r13, rax
    jnc  .nr_d
    mov  r13, 0
    jmp  .nr_d
.nr_scan:
    mov  dword [rbx + Q_WCOL], -1
    call .q_collect
    mov  r13, 0                         ; the largest integer key (none: next is 1)
    mov  r12, 0
.nr_l:
    cmp  r12, [rbx + Q_RN]
    jae  .nr_d
    mov  rax, [rbx + Q_ROWS]
    mov  rdi, [rax + r12*8]
    call .q_sortkey
    jc   .nr_n
    test r12, r12                       ; rows are in key order: integers first, by value,
    jz   .nr_first                      ;  so the first is the smallest; any later one wins
    cmp  rax, r13
    jle  .nr_n
.nr_first:
    mov  r13, rax
.nr_n:
    inc  r12
    jmp  .nr_l
.nr_d:
    lea  rax, [r13 + 1]
    mov  [rbx + Q_RID0], rax
    mov  byte [rbx + Q_RID0K], 1
    mov  byte [rbx + Q_RIDK], 1
    pop  r13
    pop  r12
.nr_have:
    mov  rcx, 0x8000000000000000        ; one past 2^63 - 1: none left (no wrap to negative rowids)
    cmp  rax, rcx
    je   .nr_full
    lea  rcx, [rax + 1]
    mov  [rbx + Q_RID], rcx
    ret
.nr_full:
    lea  rsi, [.q_e_ridfull]
    mov  rdx, 0
    jmp  .q_fail

; .q_refhex  rbx = H, rdi = value slot of the REFERENCES column -> rax = 16 hex (Q_REFH) or 0
;   the parent row's phi address: phi_tau("u/<value>")
.q_refhex:
    cmp  qword [rdi], T_INT
    jb   .rh_no
    push rdi
    call .q_pktext                      ; rsi/rcx
    pop  rdi
    mov  eax, [rbx + Q_REFC]            ; "u/<value>" longer than a key can be: no parent (as the C build)
    imul rax, rax, C_SZ
    mov  rdx, [rbx + Q_COLS + rax + 32]
    lea  rdx, [rdx + rcx + 1]
    cmp  rdx, 1024
    ja   .rh_no
    mov  rdx, rsi
    mov  r8, rcx
    mov  eax, [rbx + Q_REFC]
    imul rax, rax, C_SZ
    mov  rsi, [rbx + Q_COLS + rax + 24]
    mov  rcx, [rbx + Q_COLS + rax + 32]
    call .q_key
    mov  rdi, rax
    call .hz_key_phi
    lea  rdi, [rbx + Q_REFH + 16]
    mov  byte [rdi], 0
    mov  ecx, 16
.rh_l:
    dec  rdi
    mov  edx, eax
    and  edx, 15
    push rax
    mov  eax, edx
    call .q_hexd
    mov  [rdi], al
    pop  rax
    shr  rax, 4
    dec  ecx
    jnz  .rh_l
    lea  rax, [rbx + Q_REFH]
    ret
.rh_no:
    mov  eax, 0
    ret

; .q_rowjson  rbx = H     Q_VALS (present ones, in column order) -> Q_JB / Q_JLEN
.q_rowjson:
    push r12
    push r13
    mov  qword [rbx + Q_JLEN], 0
    mov  al, '{'
    call .jb_c
    mov  r13d, 0                        ; written any
    mov  r12d, 0
.rj_l:
    cmp  r12d, [rbx + Q_NCOL]
    jae  .rj_d
    imul rax, r12, V_SZ
    cmp  qword [rbx + Q_VALS + rax], T_NONE
    je   .rj_n
    test r13d, r13d
    jz   .rj_k
    mov  al, ','
    call .jb_c
.rj_k:
    mov  r13d, 1
    imul rax, r12, C_SZ
    mov  rsi, [rbx + Q_COLS + rax]
    mov  rcx, [rbx + Q_COLS + rax + 8]
    mov  edx, 0
    call .jb_jstr
    mov  al, ':'
    call .jb_c
    imul rdi, r12, V_SZ
    lea  rdi, [rbx + Q_VALS + rdi]
    call .jb_val
.rj_n:
    inc  r12d
    jmp  .rj_l
.rj_d:
    mov  al, '}'
    call .jb_c
    pop  r13
    pop  r12
    ret

; .q_row  rbx = H, r15d = pass (0 check, 1 write)    one VALUES row
.q_row:
    push r12
    push r13
    call .q_affinity
    mov  qword [rbx + Q_REFP], 0        ; the lattice parent, before Q_KEY holds the row's key
    cmp  r15d, 1
    jne  .rw_k0
    cmp  dword [rbx + Q_REFC], -1
    je   .rw_k0
    mov  eax, [rbx + Q_REFC]
    imul rdi, rax, V_SZ
    lea  rdi, [rbx + Q_VALS + rdi]
    call .q_refhex
    mov  [rbx + Q_REFP], rax
.rw_k0:
    ; the key
    mov  eax, [rbx + Q_PK]
    cmp  eax, -1
    je   .rw_rowid
    imul rdi, rax, V_SZ
    lea  rdi, [rbx + Q_VALS + rdi]
    cmp  qword [rdi], T_INT
    jb   .rw_rowid
    call .q_pktext
    jmp  .rw_key
.rw_rowid:
    call .q_next_rowid
    mov  ecx, [rbx + Q_PK]
    cmp  ecx, -1
    je   .rw_ri
    imul rcx, rcx, V_SZ
    mov  qword [rbx + Q_VALS + rcx], T_INT
    mov  [rbx + Q_VALS + rcx + 8], rax
.rw_ri:
    call .q_itoa
.rw_key:
    mov  rdx, rsi
    mov  r8, rcx
    mov  rax, [rbx + Q_TNLEN]
    lea  rax, [rax + rcx + 1]
    cmp  rax, 1024
    ja   .rw_long
    mov  rsi, [rbx + Q_TNAME]
    mov  rcx, [rbx + Q_TNLEN]
    call .q_key
    call .q_notnull
    ; is the key taken?
    lea  rdi, [rbx + Q_KEY]
    call .hz_key_phi
    mov  rdi, rbx
    mov  rsi, rax
    call .hz_find
    mov  r12, rsi                       ; phi
    mov  r13d, 0
    test rax, rax
    jz   .rw_mine
    cmp  byte [rax + R_DEL], 0
    jne  .rw_mine
    mov  r13d, 1
.rw_mine:                               ; pass 0: an earlier row of this statement with the key
    cmp  r15d, 0
    jne  .rw_dd
    mov  ecx, 0
.rw_ml:
    cmp  ecx, [rbx + Q_NPH]
    jae  .rw_madd
    cmp  r12, [rbx + Q_PHIS + rcx*8]
    je   .rw_mdup
    inc  ecx
    jmp  .rw_ml
.rw_mdup:
    mov  r13d, 1
    jmp  .rw_dd
.rw_madd:
    cmp  ecx, Q_PHMAX
    jae  .rw_mmany
    mov  [rbx + Q_PHIS + rcx*8], r12
    inc  dword [rbx + Q_NPH]
.rw_dd:
    mov  r12d, r13d
.rw_free:
    test r12d, r12d
    jz   .rw_go
    cmp  qword [rbx + Q_CONF], 1
    je   .rw_go                         ; OR REPLACE
    cmp  qword [rbx + Q_CONF], 2
    je   .rw_r                          ; OR IGNORE: leave it
    cmp  r15d, 0
    jne  .rw_go
    mov  eax, [rbx + Q_PK]              ; "UNIQUE constraint failed: t.c"
    lea  rdx, [.q_s_rowid]
    mov  ecx, 5
    cmp  eax, -1
    je   .rw_uq
    imul rax, rax, C_SZ
    mov  rdx, [rbx + Q_COLS + rax]
    mov  rcx, [rbx + Q_COLS + rax + 8]
.rw_uq:
    lea  rsi, [.q_e_unique]
    jmp  .q_fail_tc
.rw_go:
    cmp  r15d, 1
    jne  .rw_r
    call .q_rowjson
    mov  r13, [rbx + Q_REFP]
.rw_put:
    mov  rdi, rbx
    lea  rsi, [rbx + Q_KEY]
    lea  rdx, [rbx + Q_TZ]
    mov  rcx, r13
    mov  r8, [rbx + Q_JB]
    mov  r9, [rbx + Q_JLEN]
    call .hz_put
    cmp  eax, ERR_SEAL
    je   .qe_seal
    test eax, eax
    jnz  .qe_fail
.rw_r:
    pop  r13
    pop  r12
    ret
.rw_mmany:
    lea  rsi, [.q_e_rows]
    mov  rdx, 0
    jmp  .q_fail
.rw_long:
    lea  rsi, [.q_e_keylong]
    mov  rdx, 0
    jmp  .q_fail

; SELECT * | COUNT(*) | col, ... FROM t [WHERE col = v]
.st_select:
    call .q_next
    mov  dword [rbx + Q_SELN], 0
    mov  al, '*'
    call .q_mark
    jne  .se_count
    call .q_next
    mov  dword [rbx + Q_SELN], -2       ; every column
    jmp  .se_from
.se_count:
    lea  rdi, [.q_k_count]
    call .q_kw
    jne  .se_cols
    call .q_next
    mov  al, '('
    call .q_wantm
    mov  al, '*'
    call .q_wantm
    mov  al, ')'
    call .q_wantm
    mov  dword [rbx + Q_SELN], -1
    jmp  .se_from
.se_cols:
    mov  r12d, 0                        ; names now, columns once the table is known
.se_cl:
    cmp  r12d, 16
    jae  .in_many
    call .q_name
    mov  rax, r12
    shl  rax, 4
    mov  [rbx + Q_KEY + 600 + rax], rsi
    mov  [rbx + Q_KEY + 608 + rax], rcx
    inc  r12d
    mov  al, ','
    call .q_mark
    jne  .se_cld
    call .q_next
    jmp  .se_cl
.se_cld:
    mov  [rbx + Q_SELN], r12d
.se_from:
    lea  rdi, [.q_k_from]
    call .q_want
    call .q_name
    push rsi
    push rcx
    call .q_schema
    pop  rcx
    pop  rdx
    test eax, eax
    jz   .se_raw
    mov  r12d, 0
.se_res:
    cmp  r12d, [rbx + Q_SELN]
    jge  .se_resd
    mov  rax, r12
    shl  rax, 4
    mov  rsi, [rbx + Q_KEY + 600 + rax]
    mov  rcx, [rbx + Q_KEY + 608 + rax]
    call .q_colidx
    mov  [rbx + Q_SELC + r12*4], eax
    inc  r12d
    jmp  .se_res
.se_resd:
    cmp  dword [rbx + Q_SELN], -2
    jne  .se_wh
    mov  eax, [rbx + Q_NCOL]
    mov  [rbx + Q_SELN], eax
    mov  ecx, 0
.se_all:
    cmp  ecx, eax
    jae  .se_wh
    mov  [rbx + Q_SELC + rcx*4], ecx
    inc  ecx
    jmp  .se_all
.se_wh:
    call .q_where
    cmp  dword [rbx + Q_SELN], -1
    sete byte [rbx + Q_NOSORT]
    call .q_collect
    mov  byte [rbx + Q_NOSORT], 0
    cmp  dword [rbx + Q_SELN], -1
    jne  .se_rows
.se_cnt:
    cmp  qword [rbx + Q_CAP], 0         ; a prepared statement takes the number
    je   .se_cnt_out
    mov  eax, 2
    call .p_capture
    jmp  .st_done
.se_cnt_out:
    mov  rax, [rbx + Q_RN]
    call .q_itoa
    mov  rdi, rbx
    call .q_out
    mov  rdi, rbx
    call .q_nl
    jmp  .st_done
.se_raw:                                ; no schema: the C build reads raw records of that type;
    mov  dword [rbx + Q_WCOL], -1       ;  here only none (as after DROP TABLE) is answered
    mov  dword [rbx + Q_NCOL], 0
    call .q_collect
    cmp  qword [rbx + Q_RN], 0
    jne  .se_rawno
.se_rawsk:                              ; the rest of the statement: nothing can match
    cmp  qword [rbx + Q_TTYP], 0
    je   .se_rawe
    cmp  qword [rbx + Q_TTYP], 2        ; a number is still read (one past 2^4095 is an error, as in C)
    jne  .se_rawnx
    mov  rsi, [rbx + Q_TOK]
    mov  rcx, [rbx + Q_TLEN]
    call .q_text_num
    test eax, eax
    jz   .se_rawhuge
.se_rawnx:
    call .q_next
    jmp  .se_rawsk
.se_rawhuge:
    lea  rsi, [.q_e_huge]
    mov  rdx, 0
    jmp  .q_fail
.se_rawe:
    cmp  dword [rbx + Q_SELN], -1
    je   .se_cnt
    jmp  .st_done
.se_rawno:
    lea  rsi, [.q_e_raw]
    mov  rcx, [rbx + Q_TNLEN]
    mov  rdx, [rbx + Q_TNAME]
    jmp  .q_fail
.se_rows:
    cmp  qword [rbx + Q_CAP], 0         ; a prepared statement takes the rows
    je   .se_rows_out
    mov  eax, 1
    call .p_capture
    jmp  .st_done
.se_rows_out:
    mov  r12, 0
.se_r:
    cmp  r12, [rbx + Q_RN]
    jae  .st_done
    mov  rax, [rbx + Q_ROWS]
    mov  r13, [rax + r12*8]
    mov  r14d, 0
.se_c:
    cmp  r14d, [rbx + Q_SELN]
    jae  .se_rn
    test r14d, r14d
    jz   .se_c1
    mov  al, '|'
    mov  rdi, rbx
    call .q_outc
.se_c1:
    cmp  byte [rbx + Q_RIXV], 0         ; from the snapshot: the cell
    je   .se_js
    mov  r8, [rbx + Q_SNAP]
    mov  eax, [rbx + Q_SELC + r14*4]
    imul rax, [r8 + S_CAP]
    mov  rcx, [rbx + Q_RIX]
    mov  ecx, [rcx + r12*4]
    add  rax, rcx
    shl  rax, 4
    add  rax, [r8 + S_CELLS]
    mov  rsi, [rax]
    mov  ecx, [rax + 8]
    mov  rdi, rbx
    call .q_outval
    inc  r14d
    jmp  .se_c
.se_js:
    mov  eax, [rbx + Q_SELC + r14*4]
    imul rax, rax, C_SZ
    mov  rdx, [rbx + Q_COLS + rax]
    mov  rcx, [rbx + Q_COLS + rax + 8]
    mov  rdi, [r13 + R_JSON]
    mov  esi, [r13 + R_JLEN]
    call .q_jfield
    mov  rdi, rbx
    mov  rsi, rax
    mov  rcx, rdx
    call .q_outval
    inc  r14d
    jmp  .se_c
.se_rn:
    mov  rdi, rbx
    call .q_nl
    inc  r12
    jmp  .se_r

; UPDATE t SET col = v, ... [WHERE col = v]
.st_update:
    call .q_next
    call .q_name
    call .q_need_table
    lea  rdi, [.q_k_set]
    call .q_want
    lea  rdi, [rbx + Q_VALS]            ; nothing set yet
    mov  ecx, 16 * V_SZ
    mov  al, 0
    rep  stosb
.up_set:
    call .q_name
    call .q_colidx
    cmp  eax, [rbx + Q_PK]
    je   .up_pk
    push rax
    mov  al, '='
    call .q_wantm
    pop  rax
    imul rdi, rax, V_SZ
    lea  rdi, [rbx + Q_VALS + rdi]
    call .q_value
    mov  al, ','
    call .q_mark
    jne  .up_wh
    call .q_next
    jmp  .up_set
.up_wh:
    call .q_affinity
    call .q_where
    call .q_collect
    call .q_begin
    mov  r12, 0
.up_row:
    cmp  r12, [rbx + Q_RN]
    jae  .up_done
    mov  rax, [rbx + Q_ROWS]
    mov  r13, [rax + r12*8]
    ; the new row: set columns new, others as they were
    mov  qword [rbx + Q_JLEN], 0
    mov  al, '{'
    call .jb_c
    mov  r14d, 0                        ; column
    mov  r15d, 0                        ; written any
.up_c:
    cmp  r14d, [rbx + Q_NCOL]
    jae  .up_cd
    imul rax, r14, V_SZ
    cmp  qword [rbx + Q_VALS + rax], T_NONE
    jne  .up_new
    imul rax, r14, C_SZ
    mov  rdx, [rbx + Q_COLS + rax]
    mov  rcx, [rbx + Q_COLS + rax + 8]
    mov  rdi, [r13 + R_JSON]
    mov  esi, [r13 + R_JLEN]
    call .q_jfield
    test rax, rax
    jnz  .up_old
    lea  rax, [.q_k_nulll]              ; absent: written as null, as the C build does
    mov  edx, 4
.up_old:
    push rax
    push rdx
    call .up_name
    pop  rcx
    pop  rsi
    call .jb_put
    jmp  .up_cn
.up_new:
    imul rax, r14, C_SZ                 ; NOT NULL
    test qword [rbx + Q_COLS + rax + 16], 2
    jz   .up_nn
    imul rdx, r14, V_SZ
    cmp  qword [rbx + Q_VALS + rdx], T_NULL
    jne  .up_nn
    mov  rdx, [rbx + Q_COLS + rax]
    mov  rcx, [rbx + Q_COLS + rax + 8]
    lea  rsi, [.q_e_notnull]
    jmp  .q_fail_tc
.up_nn:
    call .up_name
    imul rdi, r14, V_SZ
    lea  rdi, [rbx + Q_VALS + rdi]
    call .jb_val
.up_cn:
    inc  r14d
    jmp  .up_c
.up_cd:
    mov  al, '}'
    call .jb_c
    lea  rcx, [r13 + R_REF]             ; the parent: new if its column is set
    cmp  byte [rcx], 0
    jne  .up_ref
    mov  ecx, 0
.up_ref:
    mov  eax, [rbx + Q_REFC]
    cmp  eax, -1
    je   .up_put
    imul rdi, rax, V_SZ
    lea  rdi, [rbx + Q_VALS + rdi]
    cmp  qword [rdi], T_NONE
    je   .up_put
    push rcx
    call .q_refhex
    pop  rcx
    mov  rcx, rax
.up_put:
    mov  rdi, rbx
    mov  rsi, [r13 + R_KEY]
    lea  rdx, [rbx + Q_TZ]
    mov  r8, [rbx + Q_JB]
    mov  r9, [rbx + Q_JLEN]
    call .hz_put
    inc  r12
    jmp  .up_row
.up_done:
    call .q_end
    jmp  .st_done
.up_name:                               ; [","] "name": for column r14d
    test r15d, r15d
    jz   .un_1
    mov  al, ','
    call .jb_c
.un_1:
    mov  r15d, 1
    imul rax, r14, C_SZ
    mov  rsi, [rbx + Q_COLS + rax]
    mov  rcx, [rbx + Q_COLS + rax + 8]
    mov  edx, 0
    call .jb_jstr
    mov  al, ':'
    jmp  .jb_c
.up_pk:
    lea  rsi, [.q_e_pkset]
    mov  rdx, 0
    jmp  .q_fail

; DELETE FROM t [WHERE col = v]
.st_delete:
    call .q_next
    lea  rdi, [.q_k_from]
    call .q_want
    call .q_name
    call .q_need_table
    call .q_where
    call .q_collect
    call .q_begin
    call .q_del_rows
    call .q_end
    jmp  .st_done

; BEGIN / COMMIT
.st_begin:
    call .q_next
    cmp  byte [rbx + Q_INB], 0
    jne  .st_done
    mov  byte [rbx + Q_INB], 1
    mov  rdi, rbx
    call .hz_begin
    jmp  .st_done
.st_commit:
    call .q_next
    cmp  byte [rbx + Q_INB], 0
    je   .st_done
    mov  byte [rbx + Q_INB], 0
    call .q_end
    jmp  .st_done

; ════════════════════════════════════════════════════════════════════════════
; PREPARED STATEMENTS  (the sqlite3 shape: prepare, bind, step, column, reset, finalize)
; ════════════════════════════════════════════════════════════════════════════
; .p_capture  rbx = H, eax = 1 rows / 2 COUNT(*)    a SELECT's answer into Q_CAP
.p_capture:
    push r12
    push r13
    mov  r12, [rbx + Q_CAP]
    mov  [r12 + ST_KIND], rax
    cmp  eax, 2
    jne  .pc_rows
    mov  rax, [rbx + Q_RN]
    mov  [r12 + ST_COUNT], rax
    mov  qword [r12 + ST_RN], 1
    mov  qword [r12 + ST_NCOL], 1
    lea  rax, [.q_s_count]
    mov  [r12 + ST_CN], rax
    mov  qword [r12 + ST_CN + 8], 8
    mov  qword [r12 + ST_LANE], 0
    jmp  .pc_r
.pc_rows:
    mov  rax, [rbx + Q_RN]              ; the records
    cmp  rax, [r12 + ST_RCAP]
    jbe  .pc_fit
    lea  rsi, [rax*8 + 64]
    shl  rsi, 1
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .pc_r
    mov  [r12 + ST_ROWS], rax
    mov  rax, [rbx + Q_RN]
    lea  rax, [rax*2 + 16]
    mov  [r12 + ST_RCAP], rax
.pc_fit:
    mov  rcx, [rbx + Q_RN]
    mov  [r12 + ST_RN], rcx
    mov  rsi, [rbx + Q_ROWS]
    mov  rdi, [r12 + ST_ROWS]
    shl  rcx, 3
    rep  movsb
    movsxd rax, dword [rbx + Q_SELN]    ; the columns
    test rax, rax
    jns  .pc_n
    mov  eax, 0
.pc_n:
    mov  [r12 + ST_NCOL], rax
    mov  ecx, 0
.pc_c:
    cmp  rcx, rax
    jae  .pc_lane
    mov  edx, [rbx + Q_SELC + rcx*4]
    mov  [r12 + ST_SELC + rcx*4], edx
    imul rdx, rdx, C_SZ
    mov  r8, [rbx + Q_COLS + rdx]
    mov  r9, [rbx + Q_COLS + rdx + 8]
    mov  r10, rcx
    shl  r10, 4
    mov  [r12 + ST_CN + r10], r8
    mov  [r12 + ST_CN + r10 + 8], r9
    inc  rcx
    jmp  .pc_c
.pc_lane:                               ; SELECT ... WHERE pk = ?: the key lane next time
    mov  qword [r12 + ST_LANE], 0
    cmp  byte [rbx + Q_COLLPK], 0
    je   .pc_r
    cmp  qword [rbx + Q_WPAR], 0
    jl   .pc_r
    cmp  qword [rbx + Q_CUR], 0
    je   .pc_r
    mov  rax, [rbx + Q_WPAR]
    mov  [r12 + ST_LPAR], rax
    mov  rax, [rbx + Q_CUR]
    mov  [r12 + ST_ENTRY], rax
    mov  rax, [rbx + Q_SREC]
    mov  [r12 + ST_SREC], rax
    mov  qword [r12 + ST_LANE], 1
    mov  byte [r12 + ST_LAFF], 0
    mov  eax, [rbx + Q_PK]
    cmp  eax, -1
    je   .pc_r
    imul rax, rax, C_SZ
    test qword [rbx + Q_COLS + rax + 16], 1
    jz   .pc_r
    mov  byte [r12 + ST_LAFF], 1
.pc_r:
    pop  r13
    pop  r12
    ret

; .hz_prepare  rdi = H, rsi = SQL text -> rax = statement (0: out of memory)
;   nothing runs until the first step; '?' marks a value bound later (1, 2, ...)
.hz_prepare:
    push rbx
    push r12
    push r13
    push r14
    sub  rsp, 8
    mov  rbx, rdi
    mov  r13, rsi
    mov  rdi, rsi
    mov  rsi, 1 << 30
    call .hz_strnlen
    mov  r14, rax                       ; length
    lea  r8, [rbx + Q_PFREE]            ; a finished one with room for the text
.pp_f:
    mov  r12, [r8]
    test r12, r12
    jz   .pp_new
    lea  rax, [r14 + 1]
    cmp  rax, [r12 + ST_TCAP]
    jbe  .pp_take
    lea  r8, [r12 + ST_NEXT]
    jmp  .pp_f
.pp_take:
    mov  rax, [r12 + ST_NEXT]
    mov  [r8], rax
    jmp  .pp_init
.pp_new:
    mov  rdi, rbx
    mov  esi, ST_SIZE
    call .hz_alloc
    test rax, rax
    jz   .pp_fail
    mov  r12, rax
    mov  rdi, rax
    mov  ecx, ST_SIZE
    mov  al, 0
    rep  stosb
    lea  rsi, [r14 + 64]
    mov  rdi, rbx
    call .hz_alloc
    test rax, rax
    jz   .pp_fail
    mov  [r12 + ST_TEXT], rax
    lea  rax, [r14 + 64]
    mov  [r12 + ST_TCAP], rax
.pp_init:
    mov  [r12 + ST_H], rbx
    mov  rdi, [r12 + ST_TEXT]
    mov  rsi, r13
    lea  rcx, [r14 + 1]
    rep  movsb
    mov  dword [r12 + ST_STATE], 0
    mov  qword [r12 + ST_POS], -1
    mov  qword [r12 + ST_RN], 0
    mov  qword [r12 + ST_KIND], 0
    mov  qword [r12 + ST_NCOL], 0
    mov  qword [r12 + ST_LANE], 0
    mov  qword [r12 + ST_VMUT], 0
    mov  qword [r12 + ST_FROW], -1
    lea  rdi, [r12 + ST_BIND]           ; every value NULL until bound
    mov  ecx, PMAX
.pp_b:
    mov  qword [rdi], T_NULL
    add  rdi, V_SZ
    dec  ecx
    jnz  .pp_b
    mov  rsi, [r12 + ST_TEXT]           ; count the '?' outside 'text'
    mov  ecx, 0
.pp_q:
    mov  al, [rsi]
    inc  rsi
    test al, al
    jz   .pp_qd
    cmp  al, 0x27
    jne  .pp_q1
.pp_qs:
    mov  al, [rsi]
    test al, al
    jz   .pp_qd
    inc  rsi
    cmp  al, 0x27
    jne  .pp_qs
    jmp  .pp_q
.pp_q1:
    cmp  al, '?'
    jne  .pp_q
    inc  ecx
    jmp  .pp_q
.pp_qd:
    cmp  ecx, PMAX
    jbe  .pp_np
    mov  ecx, PMAX
.pp_np:
    mov  [r12 + ST_NPAR], ecx
    mov  rax, r12
    jmp  .pp_r
.pp_fail:
    mov  eax, 0
.pp_r:
    add  rsp, 8
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_bind_int  rdi = statement, esi = n (from 1), rdx = value -> eax 0 / 25 (range)
.hz_bind_int:
    dec  esi
    cmp  esi, [rdi + ST_NPAR]
    jae  .pb_range
    imul rax, rsi, V_SZ
    mov  qword [rdi + ST_BIND + rax], T_INT
    mov  [rdi + ST_BIND + rax + 8], rdx
    mov  eax, 0
    ret
.pb_range:
    mov  eax, 25
    ret
; .hz_bind_null  rdi = statement, esi = n
.hz_bind_null:
    dec  esi
    cmp  esi, [rdi + ST_NPAR]
    jae  .pb_range
    imul rax, rsi, V_SZ
    mov  qword [rdi + ST_BIND + rax], T_NULL
    mov  eax, 0
    ret
; .hz_bind_text  rdi = statement, esi = n, rdx = bytes, rcx = length
;   kept in the statement's own buffer, written as SQL text is ('' for ')
.hz_bind_text:
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov  r12, rdi
    mov  rbx, [rdi + ST_H]
    dec  esi
    cmp  esi, [r12 + ST_NPAR]
    jae  .bt_range
    mov  r13d, esi
    mov  r14, rdx
    mov  r15, rcx
    mov  rax, r13                       ; room: twice the length at most
    shl  rax, 4
    lea  rax, [r12 + ST_PB + rax]
    lea  rdx, [r15*2 + 1]
    cmp  rdx, [rax + 8]
    jbe  .bt_fit
    push rax
    lea  rsi, [r15*2 + 32]
    mov  rdi, rbx
    call .hz_alloc
    mov  rdx, rax
    pop  rax
    test rdx, rdx
    jz   .bt_nomem
    mov  [rax], rdx
    lea  rdx, [r15*2 + 32]
    mov  [rax + 8], rdx
.bt_fit:
    mov  rdi, [rax]
    mov  r8, rdi
    mov  rsi, r14
    mov  rcx, r15
.bt_c:
    test rcx, rcx
    jz   .bt_d
    mov  al, [rsi]
    mov  [rdi], al
    inc  rdi
    cmp  al, 0x27
    jne  .bt_n
    mov  [rdi], al
    inc  rdi
.bt_n:
    inc  rsi
    dec  rcx
    jmp  .bt_c
.bt_d:
    imul rax, r13, V_SZ
    mov  qword [r12 + ST_BIND + rax], T_TEXT
    mov  [r12 + ST_BIND + rax + 8], r8
    sub  rdi, r8
    mov  [r12 + ST_BIND + rax + 16], rdi
    mov  eax, 0
    jmp  .bt_r
.bt_nomem:
    mov  eax, 7
    jmp  .bt_r
.bt_range:
    mov  eax, 25
.bt_r:
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret

; .hz_step  rdi = statement -> eax 100 a row / 101 done / 1 error (hz_errmsg)
.hz_step:
    push rbx
    push r12
    push r13
    mov  r12, rdi
    mov  rbx, [rdi + ST_H]
    mov  eax, [r12 + ST_STATE]
    cmp  eax, 1
    je   .sp_next
    cmp  eax, 0
    jne  .sp_done
    cmp  qword [r12 + ST_LANE], 1
    jne  .sp_run
    call .p_lane                        ; SELECT ... WHERE pk = ?: one probe, no parsing
    test eax, eax
    jnz  .sp_rows
.sp_run:
    mov  qword [r12 + ST_KIND], 0
    mov  qword [r12 + ST_RN], 0
    mov  [rbx + Q_PSTMT], r12
    mov  [rbx + Q_CAP], r12
    mov  qword [rbx + Q_PIX], 0
    mov  rdi, rbx
    mov  rsi, [r12 + ST_TEXT]
    call .hz_sql_exec
    mov  qword [rbx + Q_PSTMT], 0
    mov  qword [rbx + Q_CAP], 0
    test eax, eax
    jnz  .sp_err
    cmp  qword [r12 + ST_KIND], 0
    je   .sp_done
.sp_rows:
    mov  dword [r12 + ST_STATE], 1
    mov  qword [r12 + ST_POS], -1
.sp_next:
    mov  qword [r12 + ST_FROW], -1
    inc  qword [r12 + ST_POS]
    mov  rax, [r12 + ST_POS]
    cmp  rax, [r12 + ST_RN]
    jae  .sp_done
    mov  eax, SQLITE_ROW
    jmp  .sp_r
.sp_err:
    mov  dword [r12 + ST_STATE], 2
    mov  eax, 1
    jmp  .sp_r
.sp_done:
    mov  dword [r12 + ST_STATE], 2
    mov  eax, SQLITE_DONE
.sp_r:
    pop  r13
    pop  r12
    pop  rbx
    ret

; .p_lane  rbx = H, r12 = statement -> eax 1 done (rows in the statement) / 0 run it in full
;   the plan holds while the table's schema record still says what it said
.p_lane:
    push r13
    push r14
    mov  r13, [r12 + ST_ENTRY]
    mov  r14, [r12 + ST_SREC]
    mov  rax, [rbx + H_MUT]             ; nothing written and no cache entry reused
    inc  rax                            ;   since the last check: the schema is the one seen
    cmp  rax, [r12 + ST_VMUT]
    jne  .pl_chk
    mov  rax, [rbx + Q_TCN]
    cmp  rax, [r12 + ST_VTCN]
    je   .pl_ok
.pl_chk:
    cmp  byte [r14 + R_DEL], 0
    jne  .pl_no
    mov  ecx, [r14 + R_JLEN]
    cmp  rcx, [r13 + E_JLEN]
    jne  .pl_no
    mov  rsi, [r14 + R_JSON]
    mov  rdi, [r13 + E_JSON]
    repe cmpsb
    jne  .pl_no
    mov  rdi, r13
    mov  esi, 32
    call .hz_strnlen
    mov  [r12 + ST_TNL], rax
    mov  rax, [rbx + H_MUT]
    inc  rax
    mov  [r12 + ST_VMUT], rax
    mov  rax, [rbx + Q_TCN]
    mov  [r12 + ST_VTCN], rax
.pl_ok:
    mov  [rbx + Q_TNAME], r13           ; the table, as the entry names it
    mov  rax, [r12 + ST_TNL]
    mov  [rbx + Q_TNLEN], rax
    mov  qword [r12 + ST_RN], 0
    mov  qword [r12 + ST_KIND], 1
    mov  rax, [r12 + ST_LPAR]
    imul rax, rax, V_SZ
    lea  rsi, [r12 + ST_BIND + rax]
    lea  rdi, [rbx + Q_WVAL]            ; a copy: an INTEGER key takes the bound text's affinity
    mov  ecx, V_SZ
    rep  movsb
    lea  rdi, [rbx + Q_WVAL]
    cmp  byte [r12 + ST_LAFF], 0
    je   .pl_kt
    call .q_aff_int
    lea  rdi, [rbx + Q_WVAL]
.pl_kt:
    call .q_pktext
    test rsi, rsi
    jz   .pl_yes                        ; NULL: no row
    mov  rdx, rsi
    mov  r8, rcx
    mov  rsi, [rbx + Q_TNAME]
    mov  rcx, [rbx + Q_TNLEN]
    call .q_key
    mov  rdi, rax
    call .hz_key_phi
    mov  rdi, rbx
    mov  rsi, rax
    call .hz_find
    test rax, rax
    jz   .pl_yes
    cmp  byte [rax + R_DEL], 0
    jne  .pl_yes
    cmp  qword [r12 + ST_RCAP], 0
    jne  .pl_room
    push rax
    push rax
    mov  rdi, rbx
    mov  esi, 64
    call .hz_alloc
    mov  rdx, rax
    pop  rax
    pop  rax
    test rdx, rdx
    jz   .pl_no
    mov  [r12 + ST_ROWS], rdx
    mov  qword [r12 + ST_RCAP], 8
.pl_room:
    mov  rdx, [r12 + ST_ROWS]
    mov  [rdx], rax
    mov  qword [r12 + ST_RN], 1
.pl_yes:
    mov  eax, 1
    jmp  .pl_r
.pl_no:
    mov  qword [r12 + ST_LANE], 0
    mov  eax, 0
.pl_r:
    pop  r14
    pop  r13
    ret

; .hz_sreset  rdi = statement    run again on the next step (bindings stay)
.hz_sreset:
    mov  dword [rdi + ST_STATE], 0
    mov  qword [rdi + ST_POS], -1
    mov  eax, 0
    ret
; .hz_finalize  rdi = statement    done with it (kept for the next prepare)
.hz_finalize:
    test rdi, rdi
    jz   .fz_r
    mov  dword [rdi + ST_STATE], 3
    mov  rax, [rdi + ST_H]
    mov  rcx, [rax + Q_PFREE]
    mov  [rdi + ST_NEXT], rcx
    mov  [rax + Q_PFREE], rdi
.fz_r:
    mov  eax, 0
    ret
; .hz_bind_count  rdi = statement -> eax
.hz_bind_count:
    mov  eax, [rdi + ST_NPAR]
    ret
; .hz_column_count  rdi = statement -> eax
.hz_column_count:
    mov  rax, [rdi + ST_NCOL]
    ret
; .hz_column_name  rdi = statement, esi = column (from 0) -> rax name (not NUL-terminated), [rdx] = length
.hz_column_name:
    mov  r8, rdx
    mov  eax, 0
    cmp  rsi, [rdi + ST_NCOL]
    jae  .cn_r
    shl  rsi, 4
    mov  rax, [rdi + ST_CN + rsi + 8]
    test r8, r8
    jz   .cn_nl
    mov  [r8], rax
.cn_nl:
    mov  rax, [rdi + ST_CN + rsi]
.cn_r:
    ret

; .p_tok  rdi = statement, esi = column -> rax = the JSON value, rdx = length (0: NULL / none)
.p_tok:
    mov  eax, 0
    mov  edx, 0
    cmp  dword [rdi + ST_STATE], 1
    jne  .ptk_r
    cmp  rsi, [rdi + ST_NCOL]
    jae  .ptk_r
    push rsi
    push rdi
    call .p_row
    pop  rdi
    pop  rsi
    shl  rsi, 5
    mov  rax, [rdi + ST_FCOL + rsi]
    mov  rdx, [rdi + ST_FCOL + rsi + 8]
.ptk_r:
    ret

; .p_row  rdi = statement on a row: its selected columns found in one pass over
;   the row's JSON, and unescaped once into the statement's text buffer, where
;   they stay until the next step (as sqlite3_column_text's do)
.p_row:
    mov  rax, [rdi + ST_POS]
    cmp  rax, [rdi + ST_FROW]
    jne  .pr_go
    ret
.pr_go:
    push rbx
    push r12
    push r13
    push r14
    push r15
    push rbp
    mov  r15, rdi
    mov  [r15 + ST_FROW], rax
    mov  rbx, [r15 + ST_NCOL]
    mov  ecx, 0
.pr_z:
    cmp  rcx, rbx
    jae  .pr_z9
    mov  rdx, rcx
    shl  rdx, 5
    mov  qword [r15 + ST_FCOL + rdx], 0
    mov  qword [r15 + ST_FCOL + rdx + 8], 0
    inc  rcx
    jmp  .pr_z
.pr_z9:
    cmp  qword [r15 + ST_KIND], 1
    jne  .pr_done
    mov  rcx, [r15 + ST_ROWS]
    mov  r8, [rcx + rax*8]              ; the record
    mov  r12, [r8 + R_JSON]
    mov  r13d, [r8 + R_JLEN]
    add  r13, r12                       ; end
    mov  r14d, 0                        ; columns found so far
.pr_scan:
    cmp  r12, r13
    jae  .pr_found
    cmp  byte [r12], '"'
    je   .pr_key
    inc  r12
    jmp  .pr_scan
.pr_key:
    inc  r12                            ; a key: "name":
    mov  rsi, r12
    mov  r8d, 0                         ; its value, once found
    mov  r9d, 0
.pr_c:                                  ; which selected columns name this key
    cmp  r9, rbx
    jae  .pr_kd
    mov  r10, r9
    shl  r10, 4
    mov  rcx, [r15 + ST_CN + r10 + 8]
    lea  rax, [rsi + rcx]
    cmp  rax, r13
    jae  .pr_cn
    cmp  byte [rax], '"'
    jne  .pr_cn
    mov  r11, [r15 + ST_CN + r10]
    mov  edx, 0
.pr_cc:
    cmp  rdx, rcx
    jae  .pr_hit
    mov  al, [rsi + rdx]
    cmp  al, [r11 + rdx]
    jne  .pr_cn
    inc  rdx
    jmp  .pr_cc
.pr_hit:
    mov  r10, r9
    shl  r10, 5
    cmp  qword [r15 + ST_FCOL + r10], 0  ; the first one wins
    jne  .pr_cn
    test r8, r8
    jnz  .pr_set
    lea  rdi, [rsi + rcx + 2]           ; past '":'
    mov  r12, rdi
    call .q_jskip                       ; r12 -> past the value
    mov  r8, rdi
    mov  rbp, r12
    sub  rbp, rdi
    cmp  rbp, 4                         ; null is NULL
    jne  .pr_set
    cmp  dword [rdi], 'null'
    jne  .pr_set
    mov  ebp, 0
.pr_set:
    mov  [r15 + ST_FCOL + r10], r8
    mov  [r15 + ST_FCOL + r10 + 8], rbp
    inc  r14
.pr_cn:
    inc  r9
    jmp  .pr_c
.pr_kd:
    cmp  r14, rbx                       ; all found: the rest of the row is not read
    jae  .pr_found
    test r8, r8
    jnz  .pr_next
    mov  r12, rsi                       ; not selected: past the key and its value
.pr_ke:
    cmp  r12, r13
    jae  .pr_found
    mov  al, [r12]
    inc  r12
    cmp  al, '\'
    jne  .pr_kq
    inc  r12
    jmp  .pr_ke
.pr_kq:
    cmp  al, '"'
    jne  .pr_ke
    inc  r12                            ; past ':'
    call .q_jskip
.pr_next:
    cmp  r12, r13                       ; past the ',' to the next key
    jae  .pr_found
    cmp  byte [r12], '"'
    je   .pr_key
    inc  r12
    jmp  .pr_next
.pr_found:                              ; room for them all, then unescape each
    lea  rsi, [rbx + 1]
    mov  ecx, 0
.pr_s:
    cmp  rcx, rbx
    jae  .pr_s9
    mov  rdx, rcx
    shl  rdx, 5
    add  rsi, [r15 + ST_FCOL + rdx + 8]
    inc  rcx
    jmp  .pr_s
.pr_s9:
    cmp  rsi, [r15 + ST_TXCAP]
    jbe  .pr_fit
    add  rsi, rsi
    add  rsi, 64
    mov  r14, rsi
    mov  rdi, [r15 + ST_H]
    call .hz_alloc
    test rax, rax
    jz   .pr_oom
    mov  [r15 + ST_TXT], rax
    mov  [r15 + ST_TXCAP], r14
.pr_fit:
    mov  rdi, [r15 + ST_TXT]
    mov  r9d, 0
.pr_d:
    cmp  r9, rbx
    jae  .pr_done
    mov  r10, r9
    shl  r10, 5
    mov  rcx, [r15 + ST_FCOL + r10 + 8]
    test rcx, rcx
    jz   .pr_dn
    mov  rsi, [r15 + ST_FCOL + r10]
    mov  r14, rdi                       ; this column's text starts here
    cmp  byte [rsi], '"'
    jne  .pr_cp
    inc  rsi
    sub  rcx, 2
    call .p_unesc
    jmp  .pr_end
.pr_cp:
    rep  movsb
.pr_end:
    mov  byte [rdi], 0
    mov  rax, r14
    sub  rax, [r15 + ST_TXT]
    mov  [r15 + ST_FCOL + r10 + 16], rax
    mov  rax, rdi
    sub  rax, r14
    mov  [r15 + ST_FCOL + r10 + 24], rax
    inc  rdi
.pr_dn:
    inc  r9
    jmp  .pr_d
.pr_oom:                                ; no room: every column NULL
    mov  ecx, 0
.pr_o:
    cmp  rcx, rbx
    jae  .pr_done
    mov  rdx, rcx
    shl  rdx, 5
    mov  qword [r15 + ST_FCOL + rdx + 8], 0
    inc  rcx
    jmp  .pr_o
.pr_done:
    pop  rbp
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    ret

; .p_unesc  rsi = JSON string body, rcx = its length, rdi = out -> rdi past the text
;   (r9, r10 kept)
.p_unesc:
.ue_u:
    test rcx, rcx
    jle  .ue_r
    movzx eax, byte [rsi]
    inc  rsi
    dec  rcx
    cmp  al, '\'
    jne  .ue_put
    movzx eax, byte [rsi]
    inc  rsi
    dec  rcx
    cmp  al, 'n'
    jne  .ue_e1
    mov  al, 10
    jmp  .ue_put
.ue_e1:
    cmp  al, 'r'
    jne  .ue_e2
    mov  al, 13
    jmp  .ue_put
.ue_e2:
    cmp  al, 't'
    jne  .ue_e3
    mov  al, 9
    jmp  .ue_put
.ue_e3:
    cmp  al, 'b'
    jne  .ue_e4
    mov  al, 8
    jmp  .ue_put
.ue_e4:
    cmp  al, 'f'
    jne  .ue_e5
    mov  al, 12
    jmp  .ue_put
.ue_e5:
    cmp  al, 'u'
    jne  .ue_put                        ; \" \\ \/: the character itself
    mov  edx, 0                         ; \uXXXX -> UTF-8
    mov  r8d, 4
.ue_h:
    test rcx, rcx
    jle  .ue_r
    movzx eax, byte [rsi]
    inc  rsi
    dec  rcx
    or   al, 0x20
    sub  al, '0'
    cmp  al, 9
    jbe  .ue_hd
    sub  al, 'a' - '0' - 10
.ue_hd:
    and  eax, 15
    shl  edx, 4
    or   edx, eax
    dec  r8d
    jnz  .ue_h
    cmp  edx, 0x80
    jae  .ue_u2
    mov  [rdi], dl
    inc  rdi
    jmp  .ue_u
.ue_u2:
    cmp  edx, 0x800
    jae  .ue_u3
    mov  eax, edx
    shr  eax, 6
    or   al, 0xC0
    mov  [rdi], al
    mov  eax, edx
    and  al, 0x3F
    or   al, 0x80
    mov  [rdi + 1], al
    add  rdi, 2
    jmp  .ue_u
.ue_u3:
    mov  eax, edx
    shr  eax, 12
    or   al, 0xE0
    mov  [rdi], al
    mov  eax, edx
    shr  eax, 6
    and  al, 0x3F
    or   al, 0x80
    mov  [rdi + 1], al
    mov  eax, edx
    and  al, 0x3F
    or   al, 0x80
    mov  [rdi + 2], al
    add  rdi, 3
    jmp  .ue_u
.ue_put:
    mov  [rdi], al
    inc  rdi
    jmp  .ue_u
.ue_r:
    ret

; .hz_column_type  rdi = statement, esi = column -> eax 1 INTEGER, 2 FLOAT, 3 TEXT, 5 NULL
.hz_column_type:
    cmp  qword [rdi + ST_KIND], 2
    je   .ct_int
    call .p_tok
    test rdx, rdx
    jz   .ct_null
    cmp  byte [rax], '"'
    je   .ct_text
    mov  rsi, rax
    mov  rcx, rdx
.ct_num:                                ; a number: real if it has . e E
    mov  r8b, [rax]
    cmp  r8b, '.'
    je   .ct_real
    or   r8b, 0x20
    cmp  r8b, 'e'
    je   .ct_real
    inc  rax
    dec  rdx
    jnz  .ct_num
    call .q_text_num                    ; past 64 bits: its exact digits, as TEXT (as the C build)
    cmp  eax, 2
    je   .ct_text
.ct_int:
    mov  eax, 1
    ret
.ct_real:
    mov  eax, 2
    ret
.ct_text:
    mov  eax, 3
    ret
.ct_null:
    mov  eax, 5
    ret

; .hz_column_int  rdi = statement, esi = column -> rax (text: its leading integer; NULL: 0)
.hz_column_int:
    cmp  qword [rdi + ST_KIND], 2
    jne  .pci_t
    mov  rax, [rdi + ST_COUNT]
    ret
.pci_t:
    call .p_tok
    test rdx, rdx
    jz   .pci_0
    cmp  byte [rax], '"'
    jne  .pci_go
    inc  rax
    dec  rdx
.pci_go:
    mov  rsi, rax
    lea  r9, [rax + rdx]
    mov  eax, 0
    mov  r8d, 0
    cmp  rsi, r9
    jae  .pci_s
    cmp  byte [rsi], '-'
    jne  .pci_l
    mov  r8d, 1
    inc  rsi
.pci_l:                                 ; past 64 bits: held at the end of the range (as strtoll)
    cmp  rsi, r9
    jae  .pci_s
    movzx ecx, byte [rsi]
    sub  ecx, '0'
    cmp  ecx, 9
    ja   .pci_s
    mov  rdx, 922337203685477580        ; 2^63 / 10
    cmp  rax, rdx
    ja   .pci_sat
    lea  rax, [rax + rax*4]
    lea  rax, [rcx + rax*2]
    mov  rdx, 0x8000000000000000
    cmp  rax, rdx
    ja   .pci_sat
    inc  rsi
    jmp  .pci_l
.pci_sat:
    mov  rax, 0x8000000000000000
.pci_s:
    test r8d, r8d
    jz   .pci_p
    neg  rax                            ; 2^63 -> the smallest
    ret
.pci_p:
    mov  rdx, 0x8000000000000000
    cmp  rax, rdx
    jb   .pci_r
    mov  rax, 0x7FFFFFFFFFFFFFFF
.pci_r:
    ret
.pci_0:
    mov  eax, 0
    ret

; .hz_column_text  rdi = statement, esi = column, rdx = &length -> rax = UTF-8 text,
;   NUL-terminated, in the statement's buffer until the next column call (NULL: 0)
.hz_column_text:
    push rbx
    push r12
    mov  r12, rdi
    mov  rbx, [rdi + ST_H]
    cmp  qword [r12 + ST_KIND], 2
    je   .cx_cnt
    mov  eax, 0
    cmp  dword [r12 + ST_STATE], 1
    jne  .cx_null
    cmp  rsi, [r12 + ST_NCOL]
    jae  .cx_null
    push rdx
    push rsi
    call .p_row
    pop  rsi
    pop  rdx
    shl  rsi, 5
    cmp  qword [r12 + ST_FCOL + rsi + 8], 0
    je   .cx_null
    mov  rax, [r12 + ST_TXT]
    add  rax, [r12 + ST_FCOL + rsi + 16]
    mov  rcx, [r12 + ST_FCOL + rsi + 24]
    test rdx, rdx
    jz   .cx_r
    mov  [rdx], rcx
    jmp  .cx_r
.cx_cnt:                                ; COUNT(*)
    push rdx
    mov  rax, [r12 + ST_COUNT]
    call .q_itoa                        ; -> rsi, rcx
    cmp  qword [r12 + ST_TXCAP], 32
    jae  .cx_cf
    push rsi
    push rcx
    mov  rdi, [r12 + ST_H]
    mov  esi, 64
    call .hz_alloc
    pop  rcx
    pop  rsi
    test rax, rax
    jz   .cx_cn
    mov  [r12 + ST_TXT], rax
    mov  qword [r12 + ST_TXCAP], 64
.cx_cf:
    mov  rdi, [r12 + ST_TXT]
    mov  rdx, rcx
    rep  movsb
    mov  byte [rdi], 0
    mov  rax, [r12 + ST_TXT]
    pop  rcx
    test rcx, rcx
    jz   .cx_r
    mov  [rcx], rdx
    jmp  .cx_r
.cx_cn:
    pop  rdx
    mov  eax, 0
.cx_null:
    mov  eax, 0
    test rdx, rdx
    jz   .cx_r
    mov  qword [rdx], 0
.cx_r:
    pop  r12
    pop  rbx
    ret

; .hz_errmsg  rdi = H -> rax = the last error (NUL-terminated, "" if none yet)
.hz_errmsg:
    lea  rax, [rdi + Q_EMSG]
    ret

; ── run statements ─────────────────────────────────────────────────────────
; .hz_sql_exec  rdi = H, rsi = text     every ';'-separated statement -> eax 0 / -1
.hz_sql_exec:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    sub  rsp, 8
    mov  rbx, rdi
    mov  [rbx + Q_P], rsi
%ifndef HZ_METAL
    cmp  qword [rbx + Q_OB], 0
    jne  .sx_ob
    mov  rdi, rbx
    mov  esi, 65536
    call .hz_alloc
    mov  [rbx + Q_OB], rax
    mov  qword [rbx + Q_OLEN], 0
.sx_ob:
%endif
    mov  [rbx + Q_RET], rsp
    mov  ebp, 0                         ; result
.sx_next:
    mov  [rbx + Q_RET], rsp
    cmp  byte [rbx + H_BAD], 0          ; a store that does not match its signs answers nothing
    je   .sx_good
    mov  eax, [rbx + H_BATCH]
    mov  [rbx + Q_DEPTH], rax
    lea  rsi, [.q_e_sealed]
    mov  rdx, 0
    jmp  .q_fail
.sx_good:
    mov  eax, [rbx + H_BATCH]
    mov  [rbx + Q_DEPTH], rax
    call .q_next
    cmp  qword [rbx + Q_TTYP], 0
    je   .sx_empty
    ; the table name as a NUL-terminated type, once the statement names it
    mov  byte [rbx + Q_WROTE], 0        ; 1 = a statement that changes things (metal says ok)
    lea  rdi, [.q_k_select]
    call .q_kw
    je   .st_select
    mov  byte [rbx + Q_WROTE], 1
    lea  rdi, [.q_k_insert]
    call .q_kw
    je   .st_insert
    lea  rdi, [.q_k_update]
    call .q_kw
    je   .st_update
    lea  rdi, [.q_k_delete]
    call .q_kw
    je   .st_delete
    lea  rdi, [.q_k_create]
    call .q_kw
    je   .st_create
    lea  rdi, [.q_k_drop]
    call .q_kw
    je   .st_drop
    lea  rdi, [.q_k_begin]
    call .q_kw
    je   .st_begin
    lea  rdi, [.q_k_commit]
    call .q_kw
    je   .st_commit
    lea  rdi, [.q_k_end]
    call .q_kw
    je   .st_commit
    mov  rdx, [rbx + Q_TOK]
    mov  rcx, [rbx + Q_TLEN]
    lea  rsi, [.q_e_unknown]
    jmp  .q_fail
.st_done:
    cmp  qword [rbx + Q_TTYP], 0        ; then ';' or the end
    je   .sx_ok
    lea  rsi, [.q_e_trailing]
    mov  rdx, [rbx + Q_TOK]
    mov  rcx, [rbx + Q_TLEN]
    jmp  .q_fail
.sx_ok:
%ifdef HZ_METAL
    cmp  byte [rbx + Q_WROTE], 0
    je   .sx_semi
    lea  rsi, [.hz_m_ok]
    call .hz_puts
%endif
.sx_semi:
    mov  rsi, [rbx + Q_P]               ; past a ';', on to the next statement
    cmp  byte [rsi], ';'
    jne  .sx_end
    inc  qword [rbx + Q_P]
    jmp  .sx_next
.sx_empty:
    mov  rsi, [rbx + Q_P]
    cmp  byte [rsi], ';'
    jne  .sx_end
    inc  qword [rbx + Q_P]
    jmp  .sx_next
.sx_end:
    mov  eax, ebp
.sq_ret:
%ifndef HZ_METAL
    push rax
    push rax
    mov  rdi, rbx
    call .q_flush_out
    pop  rax
    pop  rax
%endif
    add  rsp, 8
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret

.sql_error:
    ; an error unwound the stack to Q_RET: keep it (hz_errmsg), show it unless a
    ; prepared statement ran it, close what the statement opened
    lea  rdi, [rbx + Q_EMSG]
    lea  r8, [rbx + Q_EMSG + 255]
    mov  rsi, [rbx + Q_ERR]
.er_m:
    mov  al, [rsi]
    test al, al
    jz   .er_md
    cmp  rdi, r8
    jae  .er_md
    mov  [rdi], al
    inc  rdi
    inc  rsi
    jmp  .er_m
.er_md:
    mov  rsi, [rbx + Q_TMP]             ; the detail
    test rsi, rsi
    jz   .er_z
    mov  rcx, [rbx + Q_TMP + 8]
.er_d:
    test rcx, rcx
    jz   .er_z
    mov  al, [rsi]
    cmp  rcx, -1                        ; -1: NUL-terminated
    jne  .er_d1
    test al, al
    jz   .er_z
    inc  rcx
.er_d1:
    cmp  rdi, r8
    jae  .er_z
    mov  [rdi], al
    inc  rdi
    inc  rsi
    dec  rcx
    jmp  .er_d
.er_z:
    mov  byte [rdi], 0
    cmp  qword [rbx + Q_CAP], 0
    jne  .er_close
    lea  rsi, [.q_m_error]
    mov  rdi, rbx
    call .q_outz
    lea  rsi, [rbx + Q_EMSG]
    mov  rdi, rbx
    call .q_outz
.er_nl:
    mov  rdi, rbx
    call .q_nl
.er_close:
    mov  eax, [rbx + H_BATCH]
    cmp  rax, [rbx + Q_DEPTH]
    jbe  .er_r
    mov  rdi, rbx
    call .hz_end
    jmp  .er_close
.er_r:
    mov  eax, -1
    jmp  .sq_ret

; ── words and messages ─────────────────────────────────────────────────────
.q_k_select   db 'SELECT',0
.q_k_insert   db 'INSERT',0
.q_k_update   db 'UPDATE',0
.q_k_delete   db 'DELETE',0
.q_k_create   db 'CREATE',0
.q_k_drop     db 'DROP',0
.q_k_begin    db 'BEGIN',0
.q_k_commit   db 'COMMIT',0
.q_k_end      db 'END',0
.q_k_table    db 'TABLE',0
.q_k_if       db 'IF',0
.q_k_not      db 'NOT',0
.q_k_exists   db 'EXISTS',0
.q_k_primary  db 'PRIMARY',0
.q_k_key      db 'KEY',0
.q_k_null     db 'NULL',0
.q_k_default  db 'DEFAULT',0
.q_k_references db 'REFERENCES',0
.q_k_or       db 'OR',0
.q_k_replace  db 'REPLACE',0
.q_k_ignore   db 'IGNORE',0
.q_k_into     db 'INTO',0
.q_k_values   db 'VALUES',0
.q_k_from     db 'FROM',0
.q_k_where    db 'WHERE',0
.q_k_set      db 'SET',0
.q_k_count    db 'COUNT',0
.q_k_nulll    db 'null'
.q_s_schema   db '__schema',0
.q_s_sql      db 'sql'
.q_s_rowid    db 'rowid'
.q_s_jname    db '{"name":'
.q_s_jsql     db ',"sql":'
.q_m_error    db 'Error: ',0
.q_e_unterm   db 'unterminated string',0
.q_e_real     db 'real numbers are in the C build only (integers, text, NULL here)',0
.q_e_expected db 'expected ',0
.q_e_name     db 'expected a name',0
.q_e_value    db 'expected a value (number, text or NULL)',0
.q_e_huge     db 'integer literal past 4096 bits',0
.q_e_ridfull  db 'no rowid after 9223372036854775807: give the key',0
; 2^4095 in decimal (1233 digits): integers are exact below it, as in the C build
.q_p4095      db '5221944407065762533458763553583121912899821245236918901921167416419769539857787284244134059674987791'
              db '7044505335721963141899378671909289680363161804392568263897297848827185499917018079506719185915721403'
              db '5005927973113188159419698856372836167342172293308748403954352901852035642024370059304557233988891799'
              db '0145033434694884408938929734528150951304702997897267164117346515133482215295125079861999338571077708'
              db '4691777994264574315911895721724836704390593631974823755009452067450420853083754683416692527551648604'
              db '4134775384991808184705966507606898412918594045916828375610659246423184062775112999150206172392431297'
              db '8372460973085119032529566228054128659176900438043110514171350988491011565845088390033375977425399608'
              db '1820968514268756239200745357956772999139525669980577589713555341556704529213644213989577742489147716'
              db '1767258532611634530697452993846501061481697843891439474220308003706472837459911525285821188577408160'
              db '6903155229514580684633541714282203652239499859508907328817366119251336265299498979980453997346008873'
              db '1240885922493372782962508916453523655971658277540378411092328587318664844245640976015872850122046330'
              db '8455437074192539205964902261490928669488824051563042951500651206733594863336608245755565801460390869'
              db '016718045121902354170201577095168'
.q_e_full     db 'out of memory',0
.q_e_notable  db 'no such table: ',0
.q_e_nocol    db 'no such column',0
.q_e_many     db 'more than 16 columns',0
.q_e_eof      db 'unexpected end of statement',0
.q_e_exists   db 'table already exists: ',0
.q_e_long     db 'table name longer than 31 characters',0
.q_e_sealed   db 'the store does not match its signs (wrong secret or altered data): nothing is read or written',0
.q_e_write    db 'store write failed',0
.q_e_count    db 'values do not match the columns',0
.q_e_notnull  db 'NOT NULL constraint failed: ',0
.q_e_unique   db 'UNIQUE constraint failed: ',0
.q_e_rows     db 'more than 512 rows in one INSERT here (the C build has no such limit)',0
.q_e_raw      db 'a table with no CREATE TABLE (raw records) is read by the C build only: ',0
.q_e_param    db 'a ? with no prepared statement to bind it',0
.q_s_count    db 'COUNT(*)',0
.q_e_keylong  db 'primary key too long',0
.q_e_pkset    db 'SET on the primary key: DELETE and INSERT the row instead',0
.q_e_unknown  db 'not a statement here: ',0
.q_e_trailing db 'unexpected words after the statement: ',0
