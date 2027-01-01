#define ABI_LEFT (~(ABI_KEPT | ABI_RESULTS | 1u << RSP))
#define ABI_EXTRA (1u << RCX | 3u << 18)

typedef struct { uint64_t offset; uint32_t ends, extra, needs; } CallFact;
static const CallFact *call_fact(uint64_t offset) {
    static CallFact *facts;
    static size_t count;
    if (!facts) {
        size_t room = 1 << 18;
        facts = malloc(room * sizeof(*facts));
        FILE *f = getenv("BB_CALLS") ? fopen(getenv("BB_CALLS"), "r") : NULL;
        unsigned long long at;
        unsigned ends, extra, needs;
        while (f && fscanf(f, "%llx %x %x %x", &at, &ends, &extra, &needs) == 4) {
            if (count == room) facts = realloc(facts, (room *= 2) * sizeof(*facts));
            facts[count++] = (CallFact){at, ends, extra, needs};
        }
        if (f) fclose(f);
    }
    return bsearch(&offset, facts, count, sizeof(*facts), by_offset);
}
static uint32_t call_extra(uint64_t offset) { const CallFact *k = call_fact(offset); return k ? k->extra : 0; }
static uint64_t call_target(const Insn *x) { return x->in.op[0].type == OP_IMM ? x->off + (uint64_t)x->in.op[0].disp : 0; }
static uint32_t call_needs(const Insn *x) {
    const uint64_t t = call_target(x);
    const CallFact *k = t && is_recompiled(t) ? call_fact(t) : NULL;
    return k ? k->needs : ABI_ARGUMENTS;
}
static int call_ends(const Insn *x) {
    const CallFact *k = x->in.mnemonic == M(CALL) && call_target(x) ? call_fact(call_target(x)) : NULL;
    return k && k->ends;
}
static FILE *learnt(void) {
    static FILE *f;
    if (!f && !(f = fopen(getenv("BB_LEARNT") ? getenv("BB_LEARNT") : "/dev/null", "w")) && !(f = fopen("NUL", "w"))) { perror("BB_LEARNT"); exit(1); }
    return f;
}

enum { SY_OTHER, SY_ENTRY, SY_STACK };
typedef struct { int kind; int64_t at; } Sym;
typedef struct {
    int reached;
    uint32_t garbage, low, sure;
    Sym r[16];
    int64_t slot[16];
    unsigned char has[16];
} CallState;
#define UNKNOWN ((Sym){SY_OTHER, 0})
static int state_join(CallState *to, const CallState *from) {
    if (!to->reached) { *to = *from; return 1; }
    int changed = (to->garbage | from->garbage) != to->garbage || (to->low | from->low) != to->low || (to->sure & ~from->sure);
    to->garbage |= from->garbage;
    to->low |= from->low;
    to->sure &= from->sure;
    for (int k = 0; k < 16; ++k) {
        if (to->r[k].kind != SY_OTHER && (to->r[k].kind != from->r[k].kind || to->r[k].at != from->r[k].at)) { to->r[k] = UNKNOWN; changed = 1; }
        if (to->has[k] && (!from->has[k] || from->slot[k] != to->slot[k])) { to->has[k] = 0; changed = 1; }
    }
    return changed;
}
static int on_stack(const CallState *s, const BbOp *op, int64_t *at) {
    if (op->type != OP_MEM || op->segment || op->index != 0xff || op->base > 15 || s->r[op->base].kind != SY_STACK) return 0;
    *at = s->r[op->base].at + op->disp;
    return 1;
}
static void slot_store(CallState *s, int64_t at, int size, Sym v) {
    for (int k = 0; k < 16; ++k) if (s->has[k] && at < s->slot[k] + 8 && at + size > s->slot[k]) s->has[k] = 0;
    if (size == 8 && v.kind == SY_ENTRY && !s->has[v.at]) { s->has[v.at] = 1; s->slot[v.at] = at; }
}
static Sym slot_load(const CallState *s, int64_t at) {
    for (int k = 0; k < 16; ++k) if (s->has[k] && s->slot[k] == at) return (Sym){SY_ENTRY, k};
    return UNKNOWN;
}
static int home(const CallState *s) { return s->r[RSP].kind == SY_STACK && !s->r[RSP].at; }
static uint32_t not_restored(const CallState *s) {
    uint32_t bad = 0;
    for (int k = 0; k < 16; ++k) if ((ABI_KEPT >> k & 1) && !(s->r[k].kind == SY_ENTRY && s->r[k].at == k)) bad |= 1u << k;
    return bad;
}

static uint32_t reads_low(const BbInsn *x) {
    uint32_t low = 0, all = 0;
    for (int k = 0; k < 5; ++k) {
        const BbOp *o = &x->op[k];
        if (o->type == OP_REG && o->kind == RK_GPR && o->reg < 16) *(o->size <= 2 ? &low : k || !(x->mnemonic == M(MOVZX) || x->mnemonic == M(MOVSX)) ? &all : &low) |= 1u << o->reg;
        if (o->type == OP_MEM || o->type == OP_AGEN) { if (o->base < 16) all |= 1u << o->base; if (o->index < 16) all |= 1u << o->index; }
    }
    return low & ~all;
}

static uint32_t reads_for_nothing(const BbInsn *x) {
    const BbOp *a = &x->op[0], *b = &x->op[1], *c = &x->op[2];
    const int m = x->mnemonic;
    if (gpr(a)) {
        const uint32_t bit = 1u << a->reg;
        uint32_t others = 0;
        for (int k = 1; k < 5; ++k) {
            if (gpr(&x->op[k])) others |= 1u << x->op[k].reg;
            if (x->op[k].type == OP_MEM) { if (x->op[k].base < 16) others |= 1u << x->op[k].base; if (x->op[k].index < 16) others |= 1u << x->op[k].index; }
        }
        if (m == M(PUSH) || (m == M(SBB) && gpr(b) && b->reg == a->reg)) return bit;
        if (a->size <= 2 && (m == M(MOV) || m == M(MOVZX) || m == M(MOVSX) || (m >= M(SETB) && m <= M(SETZ)))) return bit & ~others;
        return a->size <= 2 && (m == M(XOR) || m == M(SUB)) && gpr(b) && b->reg == a->reg ? bit : 0;
    }
    if (!vreg(a)) return 0;
    if (m == M(CVTSI2SS) || m == M(CVTSI2SD) || m == M(CVTSS2SD) || m == M(CVTSD2SS) || m == M(SQRTSS) || m == M(SQRTSD)) return vreg(b) && b->reg == a->reg ? 0 : 1u << (16 + a->reg);
    if ((m == M(VCVTSI2SS) || m == M(VCVTSI2SD)) && vreg(b)) return 1u << (16 + b->reg);
    if ((m == M(VCVTSS2SD) || m == M(VCVTSD2SS) || m == M(VSQRTSS) || m == M(VSQRTSD) || m == M(VROUNDSS) || m == M(VROUNDSD)) && vreg(b) && !(vreg(c) && c->reg == b->reg)) return 1u << (16 + b->reg);
    return 0;
}

static signed char *save_role;
static uint32_t saves_drop;

static uint32_t follow(Function fn, const Insn *list, size_t count, const size_t *evs, const unsigned char *is_case, uint64_t only, int *proven, int *ways_out) {
    const Range f = {fn.offset, fn.offset + fn.size};
    const uint32_t extra = call_extra(fn.offset) & ~ABI_KEPT;
    CallState *in = calloc(count + 1, sizeof(*in));
    unsigned char *table = calloc(count + 1, 1), *guessed = calloc(count + 1, 1);
    for (size_t k = 0; k < count; ++k) table[k] = computed_jump && is_case[k];
    for (size_t k = 0; k < table_target_count; ++k) { const Insn *t = bsearch(&table_targets[k], list, count, sizeof(*list), by_offset); if (t) table[t - list] = 1; }
    in[0].reached = 1;
    if (!only) in[0].garbage = in[0].low = in[0].sure = 1u << R11 | 0xffu << 24;
    for (int k = 0; k < 16; ++k) in[0].r[k] = k == RSP ? (Sym){SY_STACK, 0} : (Sym){SY_ENTRY, k};
    uint32_t read = 0, surely = 0, used = 0, saved = 0;
    int unproven = 0, keeps_saves = computed_jump, unusual = 0;
    for (size_t e = 0; e < evs[count]; ++e) keeps_saves |= events[e].kind == EV_SPILL && events[e].site == AT_STEP;
    *ways_out = 0;
    for (int changed = 1, last = 0; changed || !last;) {
        if (!changed) last = 1;
        changed = 0;
        for (size_t i = 0; i < count; ++i) {
            if (!in[i].reached) continue;
            CallState s = in[i];
            const BbInsn *x = &list[i].in;
            const BbOp *a = &x->op[0], *b = &x->op[1];
            const int m = x->mnemonic, whole = gpr(a) && a->size == 8;
            const int jump = m == M(JMP) || (cc_of(m) >= 0 && a->type == OP_IMM);
            const int out_jump = jump && a->type == OP_IMM && !(call_target(&list[i]) >= f.start && call_target(&list[i]) < f.end), far_jump = m == M(JMP) && a->type != OP_IMM;
            uint32_t writes = 0;
            int step = 0, call = 0, ret = 0;
            for (size_t e = evs[i]; e < evs[i + 1]; ++e) {
                if (events[e].kind == EV_WRITE || events[e].kind == EV_KILL) writes |= events[e].mask;
                if (events[e].kind == EV_SPILL) { step |= events[e].site == AT_STEP; call |= events[e].site == AT_CALL; ret |= events[e].site == AT_RET; }
            }
            if (step) {
                for (int k = 0; k < 5; ++k) if (gpr(&x->op[k]) && m != M(PUSH)) writes |= 1u << x->op[k].reg;
                if (m == M(CPUID)) writes |= 15u;
            }

            const uint32_t nothing = reads_for_nothing(x), low = reads_low(x);
            for (size_t e = evs[i]; e < evs[i + 1]; ++e) {
                const uint32_t k = events[e].mask, v = k & (low & k ? s.low : s.garbage) & ~nothing;
                if (events[e].kind == EV_USE && v) {
                    if (last) { read |= v; surely |= v & s.sure; }
                    s.garbage &= ~v; s.low &= ~v;
                }
                if (events[e].kind != EV_KILL && events[e].kind != EV_WRITE) continue;
                s.sure &= ~k; s.low &= ~k;
                if (events[e].kind == EV_KILL || m == M(SBB) || !(k & (nothing | low))) s.garbage &= ~k;
            }
            if (last && (ret || m == M(JMP))) read |= s.garbage & extra;
            if (call && (!only || call_target(&list[i]) == only)) s.garbage = s.low = s.sure = ABI_LEFT;

            int64_t at;
            if (last && !only) {
                int role = 0;
                Sym v = UNKNOWN;
                if (m == M(PUSH) && whole && s.r[RSP].kind == SY_STACK) v = s.r[a->reg], role = 1 + a->reg;
                else if (m == M(MOV) && gpr(b) && b->size == 8 && on_stack(&s, a, &at)) v = s.r[b->reg], role = 1 + b->reg;
                else if (m == M(POP) && whole && s.r[RSP].kind == SY_STACK) v = slot_load(&s, s.r[RSP].at), role = -1 - a->reg;
                else if (m == M(LEAVE) && s.r[RBP].kind == SY_STACK) v = slot_load(&s, s.r[RBP].at), role = -1 - RBP;
                else if (m == M(MOV) && whole && on_stack(&s, b, &at)) v = slot_load(&s, at), role = -1 - a->reg;
                if (!(v.kind == SY_ENTRY && v.at == abs(role) - 1 && (ABI_KEPT >> v.at & 1))) role = 0;
                save_role[i] = (signed char)role;
                if (role > 0) saved |= 1u << (role - 1);
                if (!role && v.kind == SY_ENTRY) used |= 1u << v.at;
                if (!role && !call && !ret && m != M(LEAVE))
                    for (size_t e = evs[i]; e < evs[i + 1]; ++e)
                        for (int k = 0; k < 16; ++k) if (events[e].kind == EV_USE && (events[e].mask >> k & 1) && s.r[k].kind == SY_ENTRY) used |= 1u << s.r[k].at;
                for (int k = 0; k < 5; ++k)
                    if (on_stack(&s, &x->op[k], &at))
                        for (int j = 0; j < 16; ++j) if (s.has[j] && at < s.slot[j] + 8 && at + (x->op[k].size ? x->op[k].size : 8) > s.slot[j] && abs(role) != 1 + j) used |= 1u << j;
                if ((out_jump && !home(&s)) || (far_jump && (table_target_count || !home(&s)))) keeps_saves = 1;
                unusual |= far_jump && home(&s);
            }

            if (m == M(PUSH)) {
                if (s.r[RSP].kind == SY_STACK) { s.r[RSP].at -= 8; slot_store(&s, s.r[RSP].at, 8, whole ? s.r[a->reg] : UNKNOWN); }
            } else if (m == M(POP) && whole) {
                const Sym v = s.r[RSP].kind == SY_STACK ? slot_load(&s, s.r[RSP].at) : UNKNOWN;
                if (s.r[RSP].kind == SY_STACK) s.r[RSP].at += 8;
                s.r[a->reg] = v;
            } else if (m == M(XCHG) && whole && gpr(b)) {
                const Sym v = s.r[a->reg]; s.r[a->reg] = s.r[b->reg]; s.r[b->reg] = v;
            } else if (m == M(LEAVE)) {
                s.r[RSP] = s.r[RBP].kind == SY_STACK ? s.r[RBP] : UNKNOWN;
                s.r[RBP] = s.r[RSP].kind == SY_STACK ? slot_load(&s, s.r[RSP].at) : UNKNOWN;
                if (s.r[RSP].kind == SY_STACK) s.r[RSP].at += 8;
            } else if (m == M(MOV) && whole && gpr(b)) {
                s.r[a->reg] = s.r[b->reg];
            } else if (m == M(MOV) && whole && on_stack(&s, b, &at)) {
                s.r[a->reg] = slot_load(&s, at);
            } else if (m == M(LEA) && whole && b->type == OP_AGEN && b->index == 0xff && b->base < 16 && s.r[b->base].kind == SY_STACK) {
                s.r[a->reg] = (Sym){SY_STACK, s.r[b->base].at + b->disp};
            } else if ((m == M(ADD) || m == M(SUB)) && whole && b->type == OP_IMM && s.r[a->reg].kind == SY_STACK) {
                s.r[a->reg].at += m == M(ADD) ? b->disp : -b->disp;
            } else if (m == M(AND) && whole && a->reg == RSP && b->type == OP_IMM) {
                s.r[RSP] = (Sym){SY_STACK, INT64_C(1) << 40};
            } else if (call) {
                for (int k = 0; k < 16; ++k) if (!((ABI_KEPT | 1u << RSP) >> k & 1)) s.r[k] = UNKNOWN;
            } else if (!ret) {
                if (a->type == OP_MEM && m != M(CMP) && m != M(TEST) && m != M(JMP) && on_stack(&s, a, &at)) slot_store(&s, at, a->size ? a->size : 8, m == M(MOV) && gpr(b) && b->size == 8 ? s.r[b->reg] : UNKNOWN);
                for (int k = 0; k < 16; ++k) if (writes >> k & 1) s.r[k] = UNKNOWN;
            }

            if (last && (ret || out_jump || (far_jump && home(&s)))) {
                ++*ways_out;
                if ((ret && !home(&s)) || ((ret || home(&s)) && not_restored(&s))) unproven = 1;
            }
            if (ret || call_ends(&list[i])) continue;
            const int tail = far_jump && !table_target_count && home(&s) && !not_restored(&s);
            for (size_t e = evs[i]; e < evs[i + 1]; ++e) {
                if (events[e].kind == EV_GOTO) changed |= state_join(&in[events[e].target], &s);
                else if (events[e].kind == EV_DISPATCH && far_jump && !tail)
                    for (size_t k = 0; k < count; ++k) if (table[k] && !(computed_jump && in[k].reached && !guessed[k])) { changed |= state_join(&in[k], &s); guessed[k] = 1; }
            }
            if (i + 1 < count && falls_to(list, count, i, f) == 0) changed |= state_join(&in[i + 1], &s);
        }
    }
    free(in); free(table); free(guessed);
    *proven = !unproven;
    if (only) return (read & ABI_EXTRA) | surely;
    saves_drop = unproven || keeps_saves ? 0 : saved & ~used;
    if (unusual) fprintf(learnt(), "u %" PRIx64 "\n", fn.offset);
    return read;
}

static uint32_t arguments_read(Function fn, const Insn *list, size_t count, const size_t *evs, const unsigned char *is_case) {
    const Range f = {fn.offset, fn.offset + fn.size};
    const uint32_t extra = call_extra(fn.offset);
    uint32_t *has = calloc(count + 1, sizeof(*has)), *passed = calloc(count + 1, sizeof(*passed)), read = 0;
    has[0] = ABI_ARGUMENTS;
    for (int changed = 1; changed;) {
        changed = 0;
#define HAS(k) do { if (mine & ~has[k]) { has[k] |= mine; changed = 1; } } while (0)
        for (size_t i = 0; i < count; ++i) {
            uint32_t mine = has[i];
            for (size_t e = evs[i]; mine && e < evs[i + 1]; ++e) {
                const SyncEvent *v = &events[e];
                const int known = v->kind == EV_SPILL && call_target(&list[i]) && is_recompiled(call_target(&list[i]));
                if (v->kind == EV_USE) read |= mine & v->mask;
                else if (v->kind == EV_KILL) mine &= ~v->mask;
                else if (v->kind == EV_GOTO) HAS(v->target);
                else if (v->kind == EV_DISPATCH) { read |= mine; for (size_t k = 0; k < count; ++k) if (is_case[k]) HAS(k); }
                else if (v->kind != EV_SPILL) continue;
                else if (v->site == AT_RET) read |= mine & (ABI_RESULTS | extra), mine = 0;
                else if (v->site == AT_CALL) *(known ? &passed[i] : &read) |= mine, mine = 0;
                else if (v->site == AT_TAIL && known) passed[i] |= mine, read |= mine & extra;
                else read |= mine;
            }
            if (mine && falls_to(list, count, i, f) == 0) HAS(i + 1);
        }
#undef HAS
    }
    read |= has[count];
    for (size_t i = 0; i < count; ++i) if (passed[i] & ~read) fprintf(learnt(), "p %" PRIx64 " %x\n", call_target(&list[i]), passed[i] & ~read);
    free(has); free(passed);
    return read;
}

static void learn_calls(Function fn, const Insn *list, size_t count, const size_t *evs, const unsigned char *is_case) {
    int proven, ways_out, ignored;
    free(save_role);
    save_role = calloc(count + 1, 1);
    const uint32_t read = follow(fn, list, count, evs, is_case, 0, &proven, &ways_out), extra = call_extra(fn.offset) & ~ABI_KEPT;
    const uint32_t reads = arguments_read(fn, list, count, evs, is_case);
    fprintf(learnt(), "f %" PRIx64 " %d %d %x\n", fn.offset, !ways_out && !computed_jump, !proven, reads);
    uint64_t *done = malloc((count + 1) * sizeof(*done));
    size_t n = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t t = call_target(&list[i]);
        const int call = list[i].in.mnemonic == M(CALL);
        if (!t || (!call && t >= fn.offset && t < fn.offset + fn.size) || (!call && !(list[i].in.mnemonic == M(JMP) || cc_of(list[i].in.mnemonic) >= 0))) continue;
        if (!call) { if (extra) fprintf(learnt(), "x %" PRIx64 " %x %" PRIx64 "\n", t, extra, fn.offset); continue; }
        int seen = !read;
        for (size_t k = 0; k < n && !seen; ++k) seen = done[k] == t;
        if (seen) continue;
        done[n++] = t;
        const uint32_t some = follow(fn, list, count, evs, is_case, t, &ignored, &ignored);
        if (some) fprintf(learnt(), "x %" PRIx64 " %x %" PRIx64 "\n", t, some, fn.offset);
    }
    free(done);
}
