#!/usr/bin/env python3
"""Hand hooks in the recompiled game code (switch/source/game/*.c), applied again after a
regeneration (scripts/recompile_all.py writes these files from scratch).

    python3 scripts/game_hooks.py          apply every hook not applied yet (idempotent)
    python3 scripts/game_hooks.py --check  report which are applied

Each hook finds its file by a label of the translated code, replaces one exact statement, and
declares the C function it calls (implemented in switch/source/x64ctx.c).
"""
import glob
import os
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "switch", "source", "game")

DECL_GRID = ("typedef uint32_t gow3_v4 __attribute__((vector_size(16))); extern volatile int g_gow3_ngrid; "
             "uint64_t gow3_grid(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, gow3_v4, gow3_v4, gow3_v4, gow3_v4); "
             "void gow3_grid_ret(uint64_t, uint64_t); /* native_grid.c */")
DECL_CULL = ("typedef struct { uint64_t done, rax; } gow3_ret2; extern volatile int g_gow3_ncull; "
             "gow3_ret2 gow3_cull_ossos(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t); "
             "void gow3_cull_ossos_ret(uint64_t, uint64_t); "
             "gow3_ret2 gow3_cull_esferas(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t); "
             "void gow3_cull_esferas_ret(uint64_t, uint64_t); /* native_cull.c */")
DECL_LISTA = ("typedef struct { uint64_t done, r12, rax; } gow3_ret3; extern volatile int g_gow3_nlista; "
              "gow3_ret3 gow3_conta_esferas(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, float, float, float, float, uint64_t, uint64_t); "
              "void gow3_conta_esferas_ret(uint64_t, uint64_t); "
              "gow3_ret3 gow3_lista_esferas(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, float, float, float, float); "
              "void gow3_lista_esferas_ret(uint64_t, uint64_t); /* native_cull.c */")
DECL_MARCA = ("typedef struct { uint64_t done, rax; } gow3_ret2; extern volatile int g_gow3_nmarca; "
              "gow3_ret2 gow3_marca_esferas(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, float, float, float, float, uint64_t, uint64_t); "
              "void gow3_marca_esferas_ret(uint64_t, uint64_t); /* native_cull.c */")
DECL_LUZ = ("extern volatile int g_gow3_nluz; "
            "uint64_t gow3_luzes(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, float, float, float, float); "
            "void gow3_luzes_passou(uint64_t, uint64_t); /* native_cull.c */")
DECL_ANIM = "struct X64Ctx; void gow3_anim_espera(struct X64Ctx *ctx, int onde); /* anim_espera.c */"

DECL_CONTADOR = "uint8_t gow3_contador(uint64_t ctx); void gow3_contador_zera(uint64_t ctx); void gow3_contador_fim(uint64_t ctx); /* som_contador.c */"
DECL_EMISSOR = ("struct X64Ctx; void gow3_emissor_atualiza(struct X64Ctx *ctx, uint64_t emitter, uint64_t rsp); "
                "void gow3_emissor_destroi(struct X64Ctx *ctx, uint64_t emitter, uint64_t rsp); /* som_emissor.c */")

HOOKS = [
    {
        # A297 (GOW3rehooked d968dd5): the screen grabs of FUN_01196b50 size their copy as trunc(size * extent *
        # rcpps(size)), which lands just below the integer (1919.9999 at 1920, 1023.9999 at 1024): the last row was never
        # copied and the Hera garden's refraction lens sampled it as black. Rounded to nearest instead (cvtss2si, the
        # MXCSR's round-to-even, in place of cvttss2si), at both sizes.
        "name": "lente do jardim de Hera: largura da captura arredondada (0x196caf)",
        "label": "L_0x196caf:",
        "old": "L_0x196caf:\n    R_rbx = (uint64_t)(uint32_t)(xv_cvt_f2i32(XV_f32(V0)[0], 1));",
        "new": "L_0x196caf:\n    /* gow3 hook (scripts/game_hooks.py): rounded, not truncated (GOW3rehooked d968dd5) */\n"
               "    R_rbx = (uint64_t)(uint32_t)(xv_cvt_f2i32(XV_f32(V0)[0], 0));",
        "decl": "",
    },
    {
        "name": "lente do jardim de Hera: altura da captura arredondada (0x196d22)",
        "label": "L_0x196d22:",
        "old": "L_0x196d22:\n    R_rax = (uint64_t)(uint32_t)(xv_cvt_f2i32(XV_f32(V2)[0], 1));",
        "new": "L_0x196d22:\n    /* gow3 hook (scripts/game_hooks.py): rounded, not truncated (GOW3rehooked d968dd5) */\n"
               "    R_rax = (uint64_t)(uint32_t)(xv_cvt_f2i32(XV_f32(V2)[0], 0));",
        "decl": "",
    },
    {
        # 2026-12-14 (GOW3rehooked 733863d, its issue 116): SCR_ChargedPress (f_0x12bce0, the push kick's charge in
        # MOV_PushKick) holds the charge once the charge animation's time plus two steps of f_0x1517b0 (the animation's
        # step of the frame, the call at 0x12bf25) reaches the animation's end; the move leaves on that end. At 29.97 Hz
        # the two steps cover 67 ms, above 30 fps less (the menu's "no limit" runs light scenes at 35-60), and when the
        # frame before the end fell short of that window the move left with X held: Kratos kicked by himself. That step
        # is the 29.97 Hz one when the frame is shorter (dt at +0x3cdca0, seconds).
        "name": "carga do push kick no passo de 29,97 Hz (0x12bf2a)",
        "label": "L_0x12bf2a:",
        "old": "L_0x12bf2a:\n    {\n        xv_u32 a = (xv_u32)(V0); xv_u32 b = (xv_u32)(V0); xv_f32 r = (xv_f32)(a);",
        "new": "L_0x12bf2a:\n    /* gow3 hook (scripts/game_hooks.py): the push kick's charge window at the 29.97 Hz step (GOW3rehooked 733863d) */\n"
               "    {\n        const float dt = *(const float*)((IMG + 0x3cdca0ULL));\n"
               "        if (dt > 0.f && dt * 29.97f < 1.f) { xv_f32 s = (xv_f32)(V0); s[0] = s[0] / (dt * 29.97f); V0 = (xv128)(s); }\n    }\n"
               "    {\n        xv_u32 a = (xv_u32)(V0); xv_u32 b = (xv_u32)(V0); xv_f32 r = (xv_f32)(a);",
        "decl": "",
    },
    {
        # A319 (GOW3rehooked ac5499e): f_0x14f890 resamples a cutscene pose next to a camera cut and overwrites the cut
        # channel the next frame compares against; with two frames in the same 30 Hz key span (our variable step) the
        # second one showed the two shots blended (camera halfway, no shadow). gow3_cut_resample (x64ctx.c) puts the
        # frame's channel back. Before live_calls: the call keeps every register synced around it.
        "name": "canal do corte de camera depois da reamostragem (0x153916)",
        "label": "L_0x153916:",
        "old": "X64_CALL_DIRECT(ctx, 0x14f890ULL, f_0x14f890);",
        "new": "/* gow3 hook (scripts/game_hooks.py): the cut channel kept (GOW3rehooked ac5499e) */ gow3_cut_resample(ctx);",
        "decl": "struct X64Ctx; void gow3_cut_resample(struct X64Ctx *ctx); /* x64ctx.c */",
    },
    {
        # A297 (GOW3rehooked 4426c2e): the Power Up menu (R_UI.WAD's PandoraMenu) moves orbs into an upgrade in DumpOrbs
        # on script event 0x64, broadcast once per game frame: the transfer ran at the frame rate. The dispatch of
        # BroadcastScriptEvent (f_0x154150, DispatchScriptEvent(script rdi, event rsi)) goes through
        # gow3_powerup_dispatch, which repeats it at a set rate (60 a second, the PS4's) while that script dumps orbs
        # (x64ctx.c). Before live_calls: the call keeps every register synced around it.
        "name": "orbes do menu de upgrade pelo relogio (0x15598d)",
        "label": "L_0x15598d:",
        "old": "L_0x15598d:\n    R_rsp -= 8; *(uint64_t*)R_rsp = IMG + 0x155992ULL;\n"
               "    ({ ctx->r12 = R_r12; ctx->r13 = R_r13; ctx->r14 = R_r14; ctx->r15 = R_r15; ctx->rax = R_rax; ctx->rbp = R_rbp; "
               "ctx->rbx = R_rbx; ctx->rcx = R_rcx; ctx->rdi = R_rdi; ctx->rsi = R_rsi; ctx->rsp = R_rsp; "
               "X64_CALL_DIRECT(ctx, 0x154150ULL, f_0x154150);",
        "new": "L_0x15598d:\n    R_rsp -= 8; *(uint64_t*)R_rsp = IMG + 0x155992ULL;\n"
               "    /* gow3 hook (scripts/game_hooks.py): the orb transfer on the clock (GOW3rehooked 4426c2e) */\n"
               "    ({ ctx->r12 = R_r12; ctx->r13 = R_r13; ctx->r14 = R_r14; ctx->r15 = R_r15; ctx->rax = R_rax; ctx->rbp = R_rbp; "
               "ctx->rbx = R_rbx; ctx->rcx = R_rcx; ctx->rdi = R_rdi; ctx->rsi = R_rsi; ctx->rsp = R_rsp; "
               "gow3_powerup_dispatch(ctx);",
        "decl": "struct X64Ctx; void gow3_powerup_dispatch(struct X64Ctx *ctx); /* x64ctx.c */",
    },
    {
        # A280 (2026-12-07): the HDR luminance passes (f_0x1642d0, HDRLuminance.fx, programs 6-10) set vertex slots 0
        # and 2 of the context and switch techniques with mask 0xffffff9f, which skips the clearing of the other slots (bit
        # 0x40 of f_0x1aae70); the inline-vertex draw f_0x1a4b50 sums every enabled slot into the stride. After a mesh draw
        # that left slot 1 on (rain drawn straight into the scene, without the composite passes 59/45 that clear the
        # slots), the stride came out 28 and the count 0x3c/28 = 2: the exposure chain drew nothing, its 1x1 kept a stale
        # value (exposure frozen for minutes) and, once cleared after "last checkpoint", 0: white screen. The other
        # slots cleared at its entry, as the bit 0x40 does; live_cmd "hdrslots 0|1"
        "name": "slots de vertice antes da luminancia HDR (f_0x1642d0)",
        "label": "L_0x1642d0:",
        "old": "L_0x1642d0:\n    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x1642d0:\n    /* gow3 hook (scripts/game_hooks.py): the context's vertex slots cleared before the HDR luminance passes */\n"
               "    gow3_hdr_slots(*(uint64_t*)((IMG + 0x14b78c0ULL)));\n"
               "    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": "void gow3_hdr_slots(uint64_t context); /* x64ctx.c */",
    },
    {
        # A267: the tiles' depth ranges of f_0x1fbbc0 by switch/source/native_tiles.c (the same float
        # operations in the same order, without the translated horizontal sums); live_cmd "ntiles 0|1|2"
        "name": "ladrilhos nativos (f_0x1fbbc0)",
        "label": "L_0x1fbbc0:",
        "old": "L_0x1fbbc0:\n    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x1fbbc0:\n    /* gow3 hook (scripts/game_hooks.py): the native version (native_tiles.c) */\n"
               "    if (g_gow3_ntiles && gow3_tiles(ctx)) return;\n"
               "    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": "struct X64Ctx; extern volatile int g_gow3_ntiles; int gow3_tiles(struct X64Ctx *ctx); /* native_tiles.c */",
    },
    {
        # A324: f_0x1fc7c0 (an object against a block of grid cells, sibling of f_0x1fbbc0) native: only the set bits
        # of the visibility mask, a row at a time, with the same float operations; it gets the promoted registers (no
        # ctx: the function stays promoted for live_calls) and returns through the function's own ret.
        # live_cmd "ngrid 0|1|2"
        "name": "grade nativa (0x1fc7c0)",
        "label": "L_0x1fc7c0:",
        "old": "L_0x1fc7c0:\n    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x1fc7c0:\n    /* gow3 hook (scripts/game_hooks.py): the native version (native_grid.c), out through the ret */\n"
               "    if (g_gow3_ngrid) {\n"
               "        const uint64_t gow3_g = gow3_grid(R_rdi, R_rsi, R_rdx, R_rcx, R_r8, R_rsp, V0, V1, V2, V3);\n"
               "        if (gow3_g & 2) { R_rax = gow3_g & 1; goto L_0x1fca97; }\n"
               "    }\n"
               "    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": DECL_GRID,
    },
    {
        "name": "grade nativa: comparacao no ret (0x1fca97)",
        "label": "L_0x1fca97:",
        "old": "L_0x1fca97:\n    ctx->rip = *(uint64_t*)R_rsp; R_rsp += 8;",
        "new": "L_0x1fca97:\n    if (__builtin_expect(g_gow3_ngrid == 2, 0)) gow3_grid_ret(R_rsp, R_rax); /* gow3 hook: ngrid 2 */\n"
               "    ctx->rip = *(uint64_t*)R_rsp; R_rsp += 8;",
        "decl": DECL_GRID,
    },
    {
        # A326: the per-model culling of f_0x2053a0, native (native_cull.c): the bone spheres
        "name": "culling nativo: esferas dos ossos (0x204e00)",
        "label": "L_0x204e00:",
        "old": "L_0x204e00:\n    { uint64_t v = R_r14; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x204e00:\n    /* gow3 hook (scripts/game_hooks.py): the native version (native_cull.c), out through the ret */\n"
               "    if (g_gow3_ncull) {\n"
               "        const gow3_ret2 gow3_c = gow3_cull_ossos(R_rdi, R_rsi, R_rdx, R_rcx, R_r8, R_r9, R_rax, R_rsp);\n"
               "        if (gow3_c.done) { R_rax = gow3_c.rax; goto L_0x2050c8; }\n"
               "    }\n"
               "    { uint64_t v = R_r14; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": DECL_CULL,
    },
    {
        "name": "culling nativo: comparacao no ret (0x2050c8)",
        "label": "L_0x2050c8:",
        "old": "L_0x2050c8:\n    ctx->rip = *(uint64_t*)R_rsp; R_rsp += 8;",
        "new": "L_0x2050c8:\n    if (__builtin_expect(g_gow3_ncull == 2, 0)) gow3_cull_ossos_ret(R_rsp, R_rax); /* gow3 hook: ncull 2 */\n"
               "    ctx->rip = *(uint64_t*)R_rsp; R_rsp += 8;",
        "decl": DECL_CULL,
    },
    {
        # A326: the spheres against the model's volume and the global frustums (f_0x205ac0), and the pairs
        "name": "culling nativo: esferas (0x2050d0)",
        "label": "L_0x2050d0:",
        "old": "L_0x2050d0:\n    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x2050d0:\n    /* gow3 hook (scripts/game_hooks.py): the native version (native_cull.c), out through the ret */\n"
               "    if (g_gow3_ncull) {\n"
               "        const gow3_ret2 gow3_c = gow3_cull_esferas(IMG, R_rdi, R_rsi, R_rcx, R_r9, R_rax, R_rsp);\n"
               "        if (gow3_c.done) { R_rax = gow3_c.rax; goto L_0x205386; }\n"
               "    }\n"
               "    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": DECL_CULL,
    },
    {
        "name": "culling nativo: comparacao no ret (0x205386)",
        "label": "L_0x205386:",
        "old": "L_0x205386:\n    ctx->rip = *(uint64_t*)R_rsp; R_rsp += 8;",
        "new": "L_0x205386:\n    if (__builtin_expect(g_gow3_ncull == 2, 0)) gow3_cull_esferas_ret(R_rsp, R_rax); /* gow3 hook: ncull 2 */\n"
               "    ctx->rip = *(uint64_t*)R_rsp; R_rsp += 8;",
        "decl": DECL_CULL,
    },
    {
        # A327: f_0x20e910's count of the entries whose sphere touches the model's (native_cull.c)
        "name": "lista nativa: contagem (0x2e2690)",
        "label": "L_0x2e2690:",
        "old": "L_0x2e2690:\n    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x2e2690:\n    /* gow3 hook (scripts/game_hooks.py): the native version (native_cull.c), out through the ret */\n"
               "    if (g_gow3_nlista) {\n"
               "        const xv_u32 gow3_s = (xv_u32)(V0);\n"
               "        const gow3_ret3 gow3_c = gow3_conta_esferas(R_rdi, R_rsi, R_rdx, R_rcx, R_r8, XV_f32(gow3_s)[0], XV_f32(gow3_s)[1],\n"
               "                                                    XV_f32(gow3_s)[2], XV_f32(gow3_s)[3], R_rax, R_rsp);\n"
               "        if (gow3_c.done) { R_rax = gow3_c.rax; goto L_0x2e28a9; }\n"
               "    }\n"
               "    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": DECL_LISTA,
    },
    {
        "name": "lista nativa: comparacao no ret (0x2e28a9)",
        "label": "L_0x2e28a9:",
        "old": "L_0x2e28a9:\n    ctx->rip = *(uint64_t*)R_rsp; R_rsp += 8;",
        "new": "L_0x2e28a9:\n    if (__builtin_expect(g_gow3_nlista == 2, 0)) gow3_conta_esferas_ret(R_rsp, R_rax); /* gow3 hook: nlista 2 */\n"
               "    ctx->rip = *(uint64_t*)R_rsp; R_rsp += 8;",
        "decl": DECL_LISTA,
    },
    {
        # A327: the loop at 0x20f4a0 that lists those entries; native up to the last iteration, which runs translated
        "name": "lista nativa: laco (0x20f48a)",
        "label": "L_0x20f48a:",
        "old": "L_0x20f48a:\n    R_rdx = (uint64_t)(uint32_t)(*(uint32_t*)(X64_ADDR(R_r10 + 0x1acULL, 0x20f48a)));",
        "new": "L_0x20f48a:\n    /* gow3 hook (scripts/game_hooks.py): entries [0, ecx - 1) native (native_cull.c), the last one translated */\n"
               "    if (g_gow3_nlista) {\n"
               "        const xv_u32 gow3_s = (xv_u32)(V3);\n"
               "        const gow3_ret3 gow3_l = gow3_lista_esferas(R_rbp, R_rcx, R_r10, R_r13, R_rax, XV_f32(gow3_s)[0], XV_f32(gow3_s)[1],\n"
               "                                                    XV_f32(gow3_s)[2], XV_f32(gow3_s)[3]);\n"
               "        if (gow3_l.done) {\n"
               "            const uint32_t gow3_last = (uint32_t)R_rcx - 1;\n"
               "            R_rdx = (uint64_t)(uint32_t)(*(uint32_t*)(X64_ADDR(R_r10 + 0x1acULL, 0x20f48a)));\n"
               "            R_rsi = (uint64_t)(*(uint64_t*)(X64_ADDR(R_rbp + 0xffffffffffffcfb0ULL, 0x20f491))) + (uint64_t)gow3_last * 0x50;\n"
               "            R_rdi = gow3_last;\n"
               "            R_r12 = gow3_l.r12;\n"
               "            R_rax = gow3_l.rax;\n"
               "            goto L_0x20f4a0;\n"
               "        }\n"
               "    }\n"
               "    R_rdx = (uint64_t)(uint32_t)(*(uint32_t*)(X64_ADDR(R_r10 + 0x1acULL, 0x20f48a)));",
        "decl": DECL_LISTA,
    },
    {
        "name": "lista nativa: comparacao na saida do laco (0x20f51c)",
        "label": "L_0x20f51c:",
        "old": "L_0x20f51c:\n    *(uint32_t*)(X64_ADDR(R_rbp + 0xffffffffffffad90ULL, 0x20f51c)) = ((uint32_t)R_rax);",
        "new": "L_0x20f51c:\n    if (__builtin_expect(g_gow3_nlista == 2, 0)) gow3_lista_esferas_ret(R_rbp, R_r12); /* gow3 hook: nlista 2 */\n"
               "    *(uint32_t*)(X64_ADDR(R_rbp + 0xffffffffffffad90ULL, 0x20f51c)) = ((uint32_t)R_rax);",
        "decl": DECL_LISTA,
    },
    {
        # A329: f_0x1c4860's marking of the entries that touch each sphere (native_cull.c)
        "name": "marca nativa (0x1c4690)",
        "label": "L_0x1c4690:",
        "old": "L_0x1c4690:\n    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x1c4690:\n    /* gow3 hook (scripts/game_hooks.py): the native version (native_cull.c), out through the ret */\n"
               "    if (g_gow3_nmarca) {\n"
               "        const xv_u32 gow3_s = (xv_u32)(V0);\n"
               "        const gow3_ret2 gow3_m = gow3_marca_esferas(R_rdi, R_rsi, R_rdx, R_rcx, R_r8, R_r9, XV_f32(gow3_s)[0], XV_f32(gow3_s)[1],\n"
               "                                                    XV_f32(gow3_s)[2], XV_f32(gow3_s)[3], R_rax, R_rsp);\n"
               "        if (gow3_m.done) { R_rax = gow3_m.rax; goto L_0x1c485a; }\n"
               "    }\n"
               "    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": DECL_MARCA,
    },
    {
        "name": "marca nativa: comparacao no ret (0x1c485a)",
        "label": "L_0x1c485a:",
        "old": "L_0x1c485a:\n    ctx->rip = *(uint64_t*)R_rsp; R_rsp += 8;",
        "new": "L_0x1c485a:\n    if (__builtin_expect(g_gow3_nmarca == 2, 0)) gow3_marca_esferas_ret(R_rsp, R_rax); /* gow3 hook: nmarca 2 */\n"
               "    ctx->rip = *(uint64_t*)R_rsp; R_rsp += 8;",
        "decl": DECL_MARCA,
    },
    {
        # A335: f_0x1fcf30's loop over the lights; those that fail the grid box test skipped natively (native_cull.c)
        "name": "luzes contra a grade (0x1fdc60)",
        "label": "L_0x1fdc60:",
        "old": "L_0x1fdc60:\n    R_r9 = (uint64_t)(uint32_t)(((uint32_t)R_rbx));",
        "new": "L_0x1fdc60:\n    /* gow3 hook (scripts/game_hooks.py): the lights that fail the test skipped natively (native_cull.c) */\n"
               "    if (g_gow3_nluz) {\n"
               "        const xv_u32 gow3_o = (xv_u32)(V14);\n"
               "        const uint64_t gow3_i = gow3_luzes(R_rbx, R_rdx, R_r10, R_r8, R_rdi, R_r14, R_rsp, IMG, XV_f32(gow3_o)[0],\n"
               "                                           XV_f32(gow3_o)[1], XV_f32(gow3_o)[2], XV_f32(gow3_o)[3]);\n"
               "        R_rdx += (gow3_i - R_rbx) * 16;\n"
               "        R_rbx = gow3_i;\n"
               "    }\n"
               "    R_r9 = (uint64_t)(uint32_t)(((uint32_t)R_rbx));",
        "decl": DECL_LUZ,
    },
    {
        "name": "luzes contra a grade: comparacao no caminho de quem passa (0x1fdd0e)",
        "label": "L_0x1fdd0e:",
        "old": "L_0x1fdd0e:\n    *(uint32_t*)(X64_ADDR(R_rsp + 0x220ULL, 0x1fdd0e)) = ((uint32_t)R_rcx);",
        "new": "L_0x1fdd0e:\n    if (__builtin_expect(g_gow3_nluz == 2, 0)) gow3_luzes_passou(R_rsp, R_rbx); /* gow3 hook: nluz 2 */\n"
               "    *(uint32_t*)(X64_ADDR(R_rsp + 0x220ULL, 0x1fdd0e)) = ((uint32_t)R_rcx);",
        "decl": DECL_LUZ,
    },
    {
        # log 209, from GOW3rehooked (FillColorLattice): the colour LUT's 32 jobs of f_0x1e08c0 only
        # when the block they read changed since that half of the buffer was filled
        "name": "LUT de cor (0x16600a)",
        "label": "L_0x16600a:",
        "old": "L_0x16600a:\n    R_rsi = (uint64_t)(uint32_t)(0x20ULL);",
        "new": "L_0x16600a:\n    /* gow3 hook (scripts/game_hooks.py): the colour LUT's 32 jobs only when its inputs changed */\n"
               "    R_rsi = gow3_lattice_jobs(R_rbx);",
        "decl": "uint64_t gow3_lattice_jobs(uint64_t effect); /* x64ctx.c */",
    },
    {
        # log 211, from GOW3rehooked (011A5DF6): the job queue's spin lock released before
        # sceKernelSignalSema wakes a worker (it found the lock still held); live_cmd "jobq 0|1"
        "name": "fila de jobs: soltar antes de sinalizar (0x1a5df6)",
        "label": "L_0x1a5df6:",
        "old": 'L_0x1a5df6:\n    R_rdi = (uint64_t)(*(uint64_t*)((IMG + 0x14ba6e8ULL)));',
        "new": 'L_0x1a5df6:\n    /* gow3 hook (scripts/game_hooks.py): the job queue unlocked before its workers are signalled */\n    ctx->hook_flag = g_gow3_jobq_unlock_first;\n    if (ctx->hook_flag) __atomic_store_n((uint64_t*)((IMG + 0x14ba6e0ULL)), 0, __ATOMIC_SEQ_CST);\n    R_rdi = (uint64_t)(*(uint64_t*)((IMG + 0x14ba6e8ULL)));',
        "decl": 'extern volatile int g_gow3_jobq_unlock_first; /* x64ctx.c */',
    },
    {
        "name": "fila de jobs: troca original pulada (0x1a5e09)",
        "label": "L_0x1a5e09:",
        "old": 'L_0x1a5e09:\n    {\n        uint64_t *_mptr = (uint64_t*)((IMG + 0x14ba6e0ULL));\n        uint64_t _val = (uint64_t)R_rax, _tmp;\n        if (((uintptr_t)_mptr & 7) == 0) _tmp = __atomic_exchange_n(_mptr, _val, __ATOMIC_SEQ_CST);\n        else { _tmp = *_mptr; *_mptr = _val; }\n        __atomic_thread_fence(__ATOMIC_SEQ_CST); /* x86 locked ops are full barriers */\n        R_rax = (uint64_t)(_tmp);\n    }',
        "new": 'L_0x1a5e09:\n    if (ctx->hook_flag) R_rax = 1; /* gow3 hook: unlocked above; the token it held */\n    else {\n        uint64_t *_mptr = (uint64_t*)((IMG + 0x14ba6e0ULL));\n        uint64_t _val = (uint64_t)R_rax, _tmp;\n        if (((uintptr_t)_mptr & 7) == 0) _tmp = __atomic_exchange_n(_mptr, _val, __ATOMIC_SEQ_CST);\n        else { _tmp = *_mptr; *_mptr = _val; }\n        __atomic_thread_fence(__ATOMIC_SEQ_CST); /* x86 locked ops are full barriers */\n        R_rax = (uint64_t)(_tmp);\n    }',
        "decl": 'extern volatile int g_gow3_jobq_unlock_first; /* x64ctx.c */',
    },
    {
        # A276 (step 3 of the memory work): the level pool's chunks above its used mark given back to the heap, in the
        # engine's frame right after f_0x1c99b0 (its compaction); switch/source/pool_trim.c
        "name": "pool de nivel: devolver acima do topo (f_0x1ea670)",
        "label": "L_0x1ea8e9:",
        "old": "L_0x1ea8e9:\n    ctx->rsp -= 8; *(uint64_t*)ctx->rsp = ctx->image_base + 0x1ea8eeULL;",
        "new": "L_0x1ea8e9:\n    /* gow3 hook (scripts/game_hooks.py): the level pool above its top back to the heap (pool_trim.c) */\n"
               "    gow3_pool_trim(ctx);\n"
               "    ctx->rsp -= 8; *(uint64_t*)ctx->rsp = ctx->image_base + 0x1ea8eeULL;",
        "decl": "struct X64Ctx; void gow3_pool_trim(struct X64Ctx *ctx); /* pool_trim.c */",
    },
    {
        # A276: who allocates in the level pool (f_0x1c8a90 raises its used mark); another thread stops the give-back
        "name": "pool de nivel: quem aloca (f_0x1c8a90)",
        "label": "L_0x1c8a90:",
        "old": "L_0x1c8a90:\n    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x1c8a90:\n    /* gow3 hook (scripts/game_hooks.py): the pool's allocating thread (pool_trim.c) */\n"
               "    gow3_pool_alloc_seen(ctx);\n"
               "    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": "struct X64Ctx; void gow3_pool_alloc_seen(struct X64Ctx *ctx); /* pool_trim.c */",
    },
    {
        # A199 (applied by hand to the promoted game_002.c until 2026-12-08): infinite health for test runs (live_cmd
        # "vidainf 1|3", the menu's Jogo tab). 0x503fe is `vmovss [r13+0x1cc], xmm0`, the character's health store
        # (GOW3rehooked's InfiniteHealth, from Celogamez's GoldHEN cheat): with g_cheat_health and the byte at r13+0x298
        # zero (the player; bit 2: everyone) the maximum at r13+0x1d0 is stored. g_cheat_health is in x64ctx.h.
        "name": "vida infinita (0x503fe)",
        "label": "L_0x503fe:",
        "old": "L_0x503fe:\n    {\n        xv_u32 r = (xv_u32)(V0);\n"
               "        xv_st(X64_ADDR(R_r13 + 0x1ccULL, 0x503fe), (xv128)(r), 4);",
        "new": "L_0x503fe:\n    {\n        xv_u32 r = (xv_u32)(V0);\n"
               "        /* gow3 hook (scripts/game_hooks.py): infinite health (cheat.c, live_cmd \"vidainf\") */\n"
               "        if (__builtin_expect(g_cheat_health, 0) &&\n"
               "            (g_cheat_health & (*(const uint8_t *)(X64_ADDR(R_r13 + 0x298ULL, 0x503fe)) == 0 ? 1 : 2)))\n"
               "            r = (xv_u32)(xv_ld(X64_ADDR(R_r13 + 0x1d0ULL, 0x503fe), 4));\n"
               "        xv_st(X64_ADDR(R_r13 + 0x1ccULL, 0x503fe), (xv128)(r), 4);",
        "decl": "",
    },
    {
        # A322 (2026-12-15): two music tracks at once. A sound context's count of live instances (+0x11d) is zeroed
        # by the sound job at 0x1d8434 and counted again instance by instance; the game thread reads it with no lock
        # (the music controller at 0xc8cf6 forgets a piece that is still playing when it reads that passing 0, and
        # then nothing stops it). switch/source/som_contador.c keeps the count from before the zero in the context's
        # padding byte +0x11f until the pass ends, and the readers below take the larger of the two.
        "name": "contador de instancias: antes do zero (0x1d8434)",
        "label": "L_0x1d8434:",
        "old": "L_0x1d8434:\n    *(uint8_t*)(X64_ADDR(R_rbx + 0x11dULL, 0x1d8434)) = (uint8_t)(0x0ULL);",
        "new": "L_0x1d8434:\n    /* gow3 hook (scripts/game_hooks.py): the count before its recount (som_contador.c) */\n"
               "    gow3_contador_zera(R_rbx);\n"
               "    *(uint8_t*)(X64_ADDR(R_rbx + 0x11dULL, 0x1d8434)) = (uint8_t)(0x0ULL);",
        "decl": DECL_CONTADOR,
    },
    {
        "name": "contador de instancias: fim da passada (0x1d94d6)",
        "label": "L_0x1d94d6:",
        "old": "L_0x1d94d6:\n    R_rax = (uint64_t)(*(uint64_t*)(X64_ADDR(R_r15, 0x1d94d6)));",
        "new": "L_0x1d94d6:\n    /* gow3 hook (scripts/game_hooks.py): the recount is over (som_contador.c) */\n"
               "    gow3_contador_fim(R_rbx);\n"
               "    R_rax = (uint64_t)(*(uint64_t*)(X64_ADDR(R_r15, 0x1d94d6)));",
        "decl": DECL_CONTADOR,
    },
    {
        "name": "contador de instancias: controle de musica (0xc8cf6)",
        "label": "L_0xc8cf6:",
        "old": "uint8_t op1 = (uint8_t)(*(uint8_t*)(X64_ADDR(R_rax + 0x11dULL, 0xc8cf6)));",
        "new": "uint8_t op1 = gow3_contador(R_rax); /* gow3 hook (scripts/game_hooks.py, som_contador.c) */",
        "decl": DECL_CONTADOR,
    },
    {
        "name": "contador de instancias: peca nova (0xc917f)",
        "label": "L_0xc917f:",
        "old": "uint8_t op1 = (uint8_t)(*(uint8_t*)(X64_ADDR(R_rdi + 0x11dULL, 0xc917f)));",
        "new": "uint8_t op1 = gow3_contador(R_rdi); /* gow3 hook (scripts/game_hooks.py, som_contador.c) */",
        "decl": DECL_CONTADOR,
    },
    {
        "name": "contador de instancias: emissor em loop (0xde033)",
        "label": "L_0xde033:",
        "old": "R_rax = (R_rax & ~0xFFULL) | ((uint64_t)(uint8_t)(*(uint8_t*)(X64_ADDR(R_rdi + 0x11dULL, 0xde033))));",
        "new": "R_rax = (R_rax & ~0xFFULL) | ((uint64_t)gow3_contador(R_rdi)); /* gow3 hook (scripts/game_hooks.py, som_contador.c) */",
        "decl": DECL_CONTADOR,
    },
    {
        # A323 (issue #4): the cloth jobs of the "Anim" group end before an object, a cloth or a cloth's simulation goes
        # (a job that starts late read a freed cloth: the crash at Pandora in Kratos' psyche); see anim_espera.c
        "name": "tecido: jobs esperados ao destruir um objeto (0x17fba8)",
        "label": "L_0x17fba8:",
        "old": "L_0x17fba8:\n    R_rax = (uint64_t)(*(uint64_t*)(X64_ADDR(R_rbx + 0x188ULL, 0x17fba8)));",
        "new": "L_0x17fba8:\n    /* gow3 hook (scripts/game_hooks.py): the cloth jobs end before the object goes (anim_espera.c) */\n"
               "    ctx->rsp = R_rsp; gow3_anim_espera(ctx, 1);\n"
               "    R_rax = (uint64_t)(*(uint64_t*)(X64_ADDR(R_rbx + 0x188ULL, 0x17fba8)));",
        "decl": DECL_ANIM,
    },
    {
        "name": "tecido: jobs esperados ao destruir o tecido (0x148ca0)",
        "label": "L_0x148ca0:",
        "old": "L_0x148ca0:\n    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x148ca0:\n    /* gow3 hook (scripts/game_hooks.py): the cloth jobs end before the cloth is freed (anim_espera.c) */\n"
               "    ctx->rsp = R_rsp; gow3_anim_espera(ctx, 2);\n"
               "    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": DECL_ANIM,
    },
    {
        "name": "tecido: jobs esperados ao reiniciar o tecido (0x148c90)",
        "label": "L_0x148c90:",
        "old": "L_0x148c90:\n    ctx->rdi = (uint64_t)(*(uint64_t*)(X64_ADDR(ctx->rdi + 0x90ULL, 0x148c90)));",
        "new": "L_0x148c90:\n    /* gow3 hook (scripts/game_hooks.py): the cloth jobs end before its simulation is reset (anim_espera.c) */\n"
               "    gow3_anim_espera(ctx, 3);\n"
               "    ctx->rdi = (uint64_t)(*(uint64_t*)(X64_ADDR(ctx->rdi + 0x90ULL, 0x148c90)));",
        "decl": DECL_ANIM,
    },
    {
        # A359 (GOW3rehooked 0f352fd, its #154/#161): music the old track left playing under the new one. The emitter's
        # update returns at once while its owner part is inactive, so a voice whose stop the script already asked for
        # (a music change) is never stopped; destroying an emitter frees its entries without stopping their voices.
        # switch/source/som_emissor.c stops them at both entries, with the game's own stop (f_0x245dc0).
        "name": "emissor de som: vozes paradas com a parte do dono inativa (0x1d8230)",
        "label": "L_0x1d8230:",
        "old": "L_0x1d8230:\n    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x1d8230:\n    /* gow3 hook (scripts/game_hooks.py): voices asked to stop, stopped while the part is inactive (som_emissor.c) */\n"
               "    gow3_emissor_atualiza(ctx, R_rdi, R_rsp);\n"
               "    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": DECL_EMISSOR,
    },
    {
        "name": "emissor de som: vozes em loop paradas antes de destruir o emissor (0x1dbff0)",
        "label": "L_0x1dbff0:",
        "old": "L_0x1dbff0:\n    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "new": "L_0x1dbff0:\n    /* gow3 hook (scripts/game_hooks.py): its repeating voices stopped before the emitter goes (som_emissor.c) */\n"
               "    gow3_emissor_destroi(ctx, R_rsi, R_rsp);\n"
               "    { uint64_t v = R_rbp; R_rsp -= 8; *(uint64_t*)R_rsp = v; }",
        "decl": DECL_EMISSOR,
    },
]


def file_with(label):
    for path in sorted(glob.glob(os.path.join(ROOT, "*.c"))):
        with open(path, encoding="utf-8", errors="replace") as f:
            if "\n" + label + "\n" in f.read():
                return path
    return None


def main():
    check = "--check" in sys.argv
    status = 0
    for hook in HOOKS:
        path = file_with(hook["label"])
        if not path:
            print(f"{hook['name']}: rotulo {hook['label']} nao encontrado")
            status = 1
            continue
        with open(path, encoding="utf-8") as f:
            text = f.read()
        if hook["new"] in text:
            print(f"{hook['name']}: aplicado ({os.path.basename(path)})")
            continue
        if check:
            print(f"{hook['name']}: NAO aplicado ({os.path.basename(path)})")
            status = 1
            continue
        if text.count(hook["old"]) != 1:
            print(f"{hook['name']}: trecho esperado nao encontrado exatamente uma vez em {os.path.basename(path)}")
            status = 1
            continue
        text = text.replace(hook["old"], hook["new"])
        if hook["decl"] and hook["decl"] not in text:
            at = text.index("\n", text.index("#include")) + 1
            text = text[:at] + hook["decl"] + "\n" + text[at:]
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        print(f"{hook['name']}: aplicado agora ({os.path.basename(path)})")
    return status


if __name__ == "__main__":
    sys.exit(main())
