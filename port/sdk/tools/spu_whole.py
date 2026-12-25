"""Whole-function emission for lifted SPU code (spu_lifter.py --whole).

find_spu_functions starts a new "function" at every branch target, so the lift is
made of basic-block sized chunks. --merge-chunks joins chunks that lie next to
each other, but a loop whose body jumps back over a call target still crosses C
functions, and with --regcache every such crossing stores and reloads all the
registers in use: dozens of quadwords per pass of an inner loop.

Here every real entry point -- a call target, an entry the caller named
(--extra-funcs, the image's entry), a chunk nothing branches to directly -- gets
ONE C function holding everything reachable from it by direct branches and
fall-through, wherever it lies. Code shared by several entries is emitted in
each. The registers are C locals, and what is loaded and stored is decided by
data flow instead of per statement:

  * on entry only the registers that are read before they are written (or that a
    path leaves unwritten but an exit stores) are loaded from ctx->gpr[];
  * wherever control leaves the C function -- a return, an indirect branch, a
    call, a stop -- the registers that may have been written since the last such
    point are stored back, so ctx->gpr[] is right whenever other code runs;
  * after a call only the registers that are still needed and that the callee may
    have written are reloaded (every one when the callee can reach an indirect
    branch or an indirect call);
  * channel operations work on the locals: the runtime behind them does not look
    at ctx->gpr[] (its diagnostics do, and see older values).

An SPU interrupt is delivered where the plain lift would deliver it from the
drain loop, except that inside a function it is looked for at the head of every
loop and wherever interrupts are switched on, not at every chunk: everything
else runs to one of those in bounded time.

`ila $rN, X ; bi $rN` -- the SPU's way of switching interrupts on or off is a
branch, so these are everywhere -- is a direct branch when the value of $rN is
known at the branch; compute_const_bi() finds the ones inside one chunk (used by
the plain lift too), the data flow here the rest.

For every chunk the output has
    NAME_ref  the plain lift of that chunk alone; its branches go to NAME'
    NAME_rc   (entry points only) the whole function
    NAME      the registered entry: NAME_rc, or NAME_ref for a chunk that is no
              entry point (an indirect branch into the middle of something: it
              runs chunk by chunk until it meets an entry point). With
              g_spu_rc_mode set, spu_rc_pick() (runtime/spu/spu_regcache.c)
              chooses: 1 the plain lift, 2 both, compared.
"""
import copy
import re

import spu_lifter as L

ALL = (1 << 128) - 1
_GPR = re.compile(r"ctx->gpr\[(\d+)\]")
_DEF = re.compile(r"ctx->gpr\[(\d+)\]\s*=(?!=)")
_IMPURE = re.compile(r"\b(spu_rdch|spu_wrch|spu_rchcnt|spu_stop|spu_halt|spu_unsupported|spu_indirect_branch|fprintf)\b")
_LSA = 0x3FFFF


def bits(m):
    n = 0
    while m:
        if m & 1:
            yield n
        m >>= 1
        n += 1


def _text_regs(t):
    d = 0
    for m in _DEF.finditer(t):
        d |= 1 << int(m.group(1))
    u = 0
    for m in _GPR.finditer(_DEF.sub("", t)):
        u |= 1 << int(m.group(1))
    return u, d


def _local(t):
    t = t.replace("spu_ls_read128(ctx, ", "spu_ls_read128_f(_ls, ").replace("spu_ls_write128(ctx, ", "spu_ls_write128_f(_ls, ")
    return _GPR.sub(lambda m: "r" + m.group(1), t)


class Op:
    """One instruction. kind: p computes on registers and local store (or a channel, or halts);
    br, cbr, call, icall, ret, bi as named (cond set: only when it holds); x leaves for good; o anything else."""
    __slots__ = ("addr", "kind", "text", "uses", "defs", "target", "reg", "cond", "ied", "insn")

    def __init__(self, insn, kind, text="", uses=0, defs=0, target=None, reg=None, cond=None, ied=None):
        self.insn, self.addr, self.kind, self.text = insn, insn.addr, kind, text
        self.uses, self.defs, self.target, self.reg, self.cond, self.ied = uses, defs, target, reg, cond, ied

    def ends(self):
        return self.cond is None and self.kind in ("br", "ret", "bi", "x")


# ---- the value of a register's preferred word, where the code makes it a constant ----

def _const_step(insn, st):
    """st (register -> value) after insn; calls and unknown writers drop what they write."""
    mn, ops = insn.mnemonic, L._ops(insn.operands)
    if mn in L._NO_RT_WRITE:
        return
    rt, v = L._dest_reg(insn), None
    try:
        if mn == "ila":
            v = int(L._imm(ops[1]), 0)
        elif mn == "il":
            v = int(L._imm(ops[1]), 0) & 0xFFFFFFFF
        elif mn == "ilhu":
            v = (int(L._imm(ops[1]), 0) & 0xFFFF) << 16
        elif mn == "iohl":
            v = st[rt] | (int(L._imm(ops[1]), 0) & 0xFFFF) if rt in st else None
        elif mn in ("ori", "ai"):
            s, i = int(L._reg(ops[1])), int(L._imm(ops[2]), 0)
            if s in st:
                v = (st[s] | (i & 0xFFFFFFFF)) if mn == "ori" else (st[s] + i) & 0xFFFFFFFF
        elif mn in ("brsl", "brasl"):
            v = insn.addr + 4
    except (ValueError, IndexError):
        v = None
    if v is None:
        st.pop(rt, None)
    else:
        st[rt] = v & 0xFFFFFFFF


def _is_return(lifter, insn, reg):
    return (reg == "0" and insn.addr not in lifter.bi_r0_jump) or insn.addr in lifter.link_return


def compute_const_bi(lifter, insns, starts):
    """{address of an indirect branch: its target} for those whose target a chunk makes itself."""
    out, st = {}, {}
    for insn in insns:
        if insn.addr in starts:
            st = {}
        reg = L._bi_target_reg(insn)
        if reg is not None and not _is_return(lifter, insn, reg):
            v = st.get(int(reg))
            if v is not None and (v & _LSA & ~3) in starts:
                out[insn.addr] = v & _LSA & ~3
        if insn.mnemonic in ("br", "bra", "bi", "iret", "stop", "stopd", "bisl", "bisled") or (
                insn.mnemonic in ("brsl", "brasl") and L.SPULifter._branch_target(insn) != insn.addr + 4):
            st = {}
        else:
            _const_step(insn, st)
    return out


# ---- decoding ----

def decode(lifter, insn, const_bi):
    mn, a = insn.mnemonic, insn.addr
    ied = 1 if insn.raw & 0x40000 else 0 if insn.raw & 0x80000 else None
    tgt = lifter._branch_target(insn)
    if mn in ("br", "bra"):
        if tgt == a:
            return Op(insn, "x", "ctx->status = SPU_STATUS_STOPPED_BY_HALT; return;")
        if tgt is None:
            return Op(insn, "p", ";")
        return Op(insn, "br", target=tgt)
    if mn in L._COND_BR and tgt is not None:
        c = lifter._cond(mn, L._reg(L._ops(insn.operands)[0]))
        return Op(insn, "cbr", uses=_text_regs(c)[0], target=tgt, cond=c)
    if mn in ("brsl", "brasl") and tgt is not None:
        rt = insn.raw & 0x7F
        link = f"ctx->gpr[{rt}] = spu_link({lifter._pc((a + 4) & 0x3FFFC)});"
        if tgt == a:
            return Op(insn, "x", f"{link} ctx->status = SPU_STATUS_STOPPED_BY_HALT; return;")
        if tgt == a + 4:
            return Op(insn, "p", link, defs=1 << rt)
        return Op(insn, "call", link, defs=1 << rt, target=tgt, reg=rt)
    if mn in ("bi", "biz", "binz", "bihz", "bihnz"):
        ops = L._ops(insn.operands)
        reg = L._bi_target_reg(insn)
        c = None if mn == "bi" else lifter._cond(mn[1:], L._reg(ops[0]))
        u = _text_regs(c)[0] if c else 0
        if _is_return(lifter, insn, reg):
            return Op(insn, "ret", uses=u, reg=int(reg), cond=c, ied=ied)
        if a in const_bi:
            return Op(insn, "cbr" if c else "br", uses=u, target=const_bi[a], cond=c, ied=ied)
        return Op(insn, "bi", uses=u, reg=int(reg), cond=c, ied=ied)
    dummy = L.LiftedFunction(name="", start_addr=a, end_addr=a)
    t = lifter._translate(insn, dummy) or ";"
    if mn == "bisl":
        return Op(insn, "icall", t)
    if mn in ("bisled", "iret", "stop", "stopd"):
        return Op(insn, "x" if t.endswith("return;") and mn != "bisled" and "if (" not in t else "o", t)
    u, d = _text_regs(t)
    if "return;" in t and not t.startswith(("if (", "{ int cfl_l")):
        return Op(insn, "x", t)
    return Op(insn, "p", t, u, d)


# ---- one function ----

class Fn:
    def __init__(self, entry):
        self.entry, self.chunks, self.resolved = entry, [], {}

    def explore(self, blocks, starts):
        """Everything reachable from the entry, following indirect branches whose target is a known constant."""
        inst, work = {self.entry: {}}, [self.entry]

        def flow(t, st):
            if t not in starts:
                return
            if t not in inst:
                inst[t] = dict(st)
            else:
                old = inst[t]
                new = {k: v for k, v in old.items() if st.get(k) == v}
                if len(new) == len(old):
                    return
                inst[t] = new
            work.append(t)

        def run(c, emit):
            st, (ops, nxt) = dict(inst[c]), blocks[c]
            for op in ops:
                t = op.target if op.kind in ("br", "cbr") else None
                if op.kind == "bi":
                    v = st.get(op.reg)
                    if v is not None and (v & _LSA & ~3) in starts:
                        t = v & _LSA & ~3
                        emit(op, t)
                if t is not None:
                    flow(t, st)
                if op.ends():
                    return
                if op.kind in ("call", "icall", "o"):
                    st = {}
                else:
                    _const_step(op.insn, st)
            if nxt is not None:
                flow(nxt, st)

        while work:
            run(work.pop(), lambda op, t: None)
        final, self.resolved = sorted(inst), {}
        for c in final:
            run(c, lambda op, t: self.resolved.__setitem__(op.addr, t))
        # the final facts may have dropped an edge found on the way: keep what is still reachable
        seen, todo = {self.entry}, [self.entry]
        while todo:
            for t in self.succ(blocks, todo.pop()):
                if t in starts and t not in seen:
                    seen.add(t)
                    todo.append(t)
        self.chunks = sorted(seen)
        self.size = sum(len(blocks[c][0]) for c in self.chunks)

    def edge(self, op):
        """(target or None) of a branch that stays a branch in this function."""
        return op.target if op.kind in ("br", "cbr") else self.resolved.get(op.addr) if op.kind == "bi" else None

    def succ(self, blocks, c):
        ops, nxt = blocks[c]
        out = [t for t in map(self.edge, ops) if t is not None]
        return out + ([nxt] if nxt is not None else [])

    def ops(self, blocks):
        for c in self.chunks:
            yield from blocks[c][0]

    # -- data flow --
    def analyse(self, blocks, fns):
        inside = set(self.chunks)
        # registers that may differ from ctx->gpr[] at each chunk's start
        self.dirty = dict.fromkeys(self.chunks, 0)
        work = list(self.chunks)
        while work:
            c = work.pop()
            d, (ops, nxt) = self.dirty[c], blocks[c]
            for op in ops:
                if op.kind == "call" or op.kind in ("icall", "o"):
                    d = 0
                    continue
                d |= op.defs
                t = self.edge(op)
                if t in inside and d & ~self.dirty[t]:
                    self.dirty[t] |= d
                    work.append(t)
            if nxt in inside and not (ops and ops[-1].ends()) and d & ~self.dirty[nxt]:
                self.dirty[nxt] |= d
                work.append(nxt)
        # loop heads: every cycle goes back to a lower address somewhere
        self.heads = {t for c in self.chunks for op in blocks[c][0] for t in [self.edge(op)]
                      if t in inside and t <= op.addr}
        # registers whose local is read later, at each chunk's start; one more pass gives them at every operation
        self.live = dict.fromkeys(self.chunks, 0)
        changed = True
        while changed:
            changed = False
            for c in reversed(self.chunks):
                v = self._back(blocks, fns, c, None)
                if v & ~self.live[c]:
                    self.live[c] |= v
                    changed = True

    def _back(self, blocks, fns, c, after):
        ops, nxt = blocks[c]
        # dirty before each operation
        d, ds = self.dirty[c], []
        for op in ops:
            ds.append(d)
            d = 0 if op.kind in ("call", "icall", "o") else d | op.defs
        live = 0
        if not (ops and ops[-1].ends()) and nxt is not None:
            live = self.live[nxt] if nxt in self.live else d
        for op, d in zip(reversed(ops), reversed(ds)):
            if after is not None:
                after[op.addr] = live
            k = op.kind
            if k == "p":
                live = (live & ~op.defs) | op.uses
            elif k == "call":
                w = fns[op.target].writes if op.target in fns else ALL
                live = ((live & ~w) | d) & ~op.defs
            elif k in ("icall", "o"):
                live = d
            else:
                t = self.edge(op)
                there = d if t is None or t not in self.live else self.live[t] | (d & 3 if op.ied == 1 else 0)
                live = (live if op.cond else 0) | op.uses | there
        if c in self.heads:
            live |= self.dirty[c] & 3
        return live

    # -- C --
    def emit(self, lifter, blocks, fns, name):
        """name(addr) -> the registered function; the whole ones are name(addr) + "_rc"."""
        inside, out = set(self.chunks), []
        pend = "ctx->int_enable && (ctx->event_status & ctx->event_mask)"

        def flush(m):
            return "".join(f"ctx->gpr[{n}] = r{n}; " for n in bits(m))

        def leave(pc):
            return f"ctx->pc = {lifter._pc(pc)}; g_spu_trampoline_fn = {name(pc)}; return;"

        def go(op, t, d):
            """Statements that take the edge to t with the registers d not yet stored."""
            s = "" if op.ied is None else f"ctx->int_enable = {op.ied}; "
            if t not in inside:
                return f"{s}{flush(d)}SPU_DIRECT(ctx, {lifter._pc(t)}, {name(t)});"
            if op.ied == 1:
                s += (f"if (__builtin_expect((ctx->event_status & ctx->event_mask) != 0, 0)) "
                      f"{{ {flush(d & (self.live[t] | 3))}{leave(t)} }} ")
            return f"{s}goto loc_{t:08X};"

        used = 0
        for op in self.ops(blocks):
            used |= op.uses | op.defs
        entry_live = self.live[self.entry]
        used |= entry_live
        for c in self.chunks:
            after = {}
            self._back(blocks, fns, c, after)
            ops, nxt = blocks[c]
            d = self.dirty[c]
            out.append(f"loc_{c:08X}:;")
            if c in self.heads:
                out.append(f"if (__builtin_expect({pend}, 0)) {{ {flush(d & (self.live[c] | 3))}{leave(c)} }}")
            for op in ops:
                k = op.kind
                if k == "p":
                    if op.text not in (";", "/* nop */;", "/* branch hint (ignored) */;"):
                        out.append(_local(op.text))
                    d |= op.defs
                elif k == "call":
                    d |= op.defs
                    fn = fns.get(op.target)
                    w = fn.writes if fn else ALL
                    ret = (op.addr + 4) & 0x3FFFC
                    callee = name(op.target) + ("_rc" if fn else "")
                    out.append(f"{_local(op.text)} {flush(d)}{{ int32_t _si = (int32_t)ctx->image_id; "
                               f"{L._drain_ret_open(lifter._pc(ret))}ctx->host_depth++; {callee}(ctx); "
                               f"spu_drain_call(ctx, {lifter._pc(op.addr + 4)}); ctx->host_depth--; "
                               f"{L._DRAIN_RET_CLOSE}spu_img_restore(ctx, _si); }}")
                    back = after[op.addr] & w
                    used |= back
                    if back:
                        out.append(" ".join(f"r{n} = ctx->gpr[{n}];" for n in bits(back)))
                    d = 0
                elif k in ("icall", "o"):
                    out.append(flush(d) + op.text)
                    back = after[op.addr]
                    used |= back
                    if back:
                        out.append(" ".join(f"r{n} = ctx->gpr[{n}];" for n in bits(back)))
                    d = 0
                elif k == "x":
                    out.append(f"{flush(d)}{op.text}")
                else:
                    t = self.edge(op)
                    if t is not None:
                        s = go(op, t, d)
                    else:
                        s = ("" if op.ied is None else f"ctx->int_enable = {op.ied}; ") + flush(d)
                        if k == "ret":
                            s += "SPU_RET(ctx);" if op.reg == 0 else f"SPU_RET_REG(ctx, {op.reg});"
                        else:
                            s += f"ctx->pc = ctx->gpr[{op.reg}]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;"
                    out.append(f"if ({_local(op.cond)}) {{ {s} }}" if op.cond else s)
            if not (ops and ops[-1].ends()):
                if nxt is None:
                    out.append(f"{flush(d)}return;")
                elif nxt not in inside:
                    out.append(f"{flush(d)}SPU_DIRECT(ctx, {lifter._pc(nxt)}, {name(nxt)});")
                else:
                    i = self.chunks.index(c) + 1
                    if i >= len(self.chunks) or self.chunks[i] != nxt:
                        out.append(f"goto loc_{nxt:08X};")
        head = ["uint8_t* const _ls = ctx->ls; (void)_ls;"]
        ins = [n for n in bits(entry_live)]
        rest = [n for n in bits(used & ~entry_live)]
        for i in range(0, len(ins), 8):
            head.append("u128 " + ", ".join(f"r{n} = ctx->gpr[{n}]" for n in ins[i:i + 8]) + ";")
        for i in range(0, len(rest), 24):
            head.append("u128 " + ", ".join(f"r{n}" for n in rest[i:i + 24]) + ";")
        if self.chunks[0] != self.entry:
            head.append(f"goto loc_{self.entry:08X};")
        return head + out


# ---- the image ----

def plan(lifter, insns, bounds, seeds):
    """(blocks, fns): blocks[start] = (operations, next chunk or None), fns[entry] = Fn, analysed."""
    lf = copy.copy(lifter)
    lf.unsupported, lf.call_targets, lf.branch_targets = {}, set(), set()
    by, starts = {i.addr: i for i in insns}, {s for s, _ in bounds}
    blocks = {}
    for s, e in bounds:
        ops, a = [], s
        while a < e and a in by:
            ops.append(decode(lf, by[a], lifter.const_bi))
            if ops[-1].ends():
                break
            a += 4
        blocks[s] = (ops, e if e in starts and not (ops and ops[-1].ends()) else None)
    calls = {op.target for ops, _ in blocks.values() for op in ops if op.kind == "call" and op.target in starts}
    direct = {op.target for ops, _ in blocks.values() for op in ops if op.kind in ("br", "cbr")}
    direct |= {n for _, n in blocks.values() if n is not None}
    fns = {}
    for s in sorted(calls | (set(seeds) & starts) | (starts - direct)):
        fns[s] = Fn(s)
        fns[s].explore(blocks, starts)
    for f in fns.values():
        f.writes, f.wild, f.callees = 0, False, set()
        for op in f.ops(blocks):
            f.writes |= op.defs
            if op.kind == "call":
                if op.target in fns:
                    f.callees.add(op.target)
                else:
                    f.wild = True
            elif op.kind in ("icall", "o", "x") or (op.kind == "bi" and op.addr not in f.resolved):
                f.wild = True
            elif op.kind in ("br", "cbr") and op.target not in starts:
                f.wild = True
    changed = True
    while changed:
        changed = False
        for f in fns.values():
            w = f.writes
            for t in f.callees:
                w |= fns[t].writes
                if fns[t].wild and not f.wild:
                    f.wild = changed = True
            if w != f.writes:
                f.writes, changed = w, True
    for f in fns.values():
        if f.wild:
            f.writes = ALL
    for f in fns.values():
        f.analyse(blocks, fns)
    return blocks, fns


def emit_functions(lifter):
    """C source lines for the image; lifter.functions holds the plain lift, one entry per chunk."""
    blocks, fns = lifter.whole
    names = {f.start_addr: f.name for f in lifter.functions}
    weak = "__attribute__((weak)) " if getattr(lifter, "weak_emit", False) else ""

    def name(a):
        return f"{lifter.prefix}spu_func_{a:08X}"

    # an entry can be run twice and compared when nothing it reaches acts outside registers and local store
    text = {f.start_addr: "\n".join(f.body_lines) for f in lifter.functions}
    ref = re.compile(r"spu_func_([0-9A-F]{8})")
    pure = {a: not _IMPURE.search(t) for a, t in text.items()}
    succ = {a: {int(x, 16) for x in ref.findall(t)} for a, t in text.items()}
    safe = {}
    for a, f in fns.items():
        seen, todo, ok = set(), [a], not f.resolved
        while todo and ok:
            n = todo.pop()
            if n in seen:
                continue
            seen.add(n)
            ok = pure.get(n, False) and not (n in fns and fns[n].resolved)
            todo.extend(succ.get(n, ()))
        safe[a] = ok
    out = ["/* --whole: NAME_ref = the plain lift of one chunk, NAME_rc = the whole function, NAME = entry"
           " (tools/spu_whole.py) */",
           "extern volatile int g_spu_rc_mode;",
           "extern volatile int g_spu_cold_log;",
           "void spu_cold_entry(spu_context* ctx, uint32_t pc);",
           "void (*spu_rc_pick(spu_context* ctx, void (*rc)(spu_context*), void (*ref)(spu_context*), int safe))(spu_context*);"]
    for f in lifter.functions:
        out.append(f"static void {f.name}_ref(spu_context* ctx);")
        if f.start_addr in fns:
            out.append(f"static void {f.name}_rc(spu_context* ctx);")
    out.append("")
    for f in lifter.functions:
        a = f.start_addr
        out.append(f"static void {f.name}_ref(spu_context* ctx) {{")
        out.extend(b if b.endswith(":") else f"    {b}" for b in f.body_lines)
        out += ["}", ""]
        if a in fns:
            out.append(f"static void {f.name}_rc(spu_context* ctx) {{")
            out.extend(b if b.startswith("loc_") else f"    {b}" for b in fns[a].emit(lifter, blocks, fns, name))
            out += ["}", ""]
            out.append(f"void {weak}{f.name}(spu_context* ctx) {{")
            out.append(f"    void (*f)(spu_context*) = {f.name}_rc;")
            out.append(f"    if (__builtin_expect(g_spu_rc_mode != 0, 0)) f = spu_rc_pick(ctx, {f.name}_rc, {f.name}_ref, {int(safe[a])});")
            out.append("    __attribute__((musttail)) return f(ctx);")
        else:
            out.append(f"void {weak}{f.name}(spu_context* ctx) {{")
            out.append(f"    if (__builtin_expect(g_spu_cold_log != 0, 0)) spu_cold_entry(ctx, 0x{a:X}u);")
            out.append(f"    __attribute__((musttail)) return {f.name}_ref(ctx);")
        out += ["}", ""]
    return out


def stats(lifter):
    blocks, fns = lifter.whole
    code = sum(len(o) for o, _ in blocks.values())
    return (f"{len(fns)} whole function(s) over {len(blocks)} chunk(s): {sum(f.size for f in fns.values())} "
            f"instructions emitted for {code}, largest {max((f.size for f in fns.values()), default=0)}, "
            f"{len(lifter.const_bi)} + {len({a for f in fns.values() for a in f.resolved})} indirect branches with a known target, "
            f"{sum(f.wild for f in fns.values())} open")
