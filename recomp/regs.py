"""Guest registers as C locals inside a recompiled function.

The translation (ppc.py) works on the CPU struct: every guest register is memory, and the C
compiler has to keep it that way, since for all it knows a guest store or a call changes any
of them. So each instruction loads its operands and stores its result, also in a loop that
touches nothing else.

localise() rewrites one function's body to work on locals instead, and moves them to and from
the struct only where other code can see it:

  * before a call, a return, a poll of the clock that has something to do, or any statement
    that is handed the CPU (a barrier), the registers the function may have written since the
    last one are stored (a spill);
  * after a call, a poll or a barrier, the registers whose value can still be used are loaded
    again (a reload), and at the function's entry the ones it uses before it sets them.

So whatever reads the struct finds in it what it found before: a callee, the interrupt
handler of a poll, a context save, a game's patch or hook. The compiler does the rest. What
may be dirty at a point is a forward analysis over the function's branches, and what is live
a backward one, in which a spill counts as a use of what it stores.

What does not go through here sees registers from the last spill: a host fault's register
dump, and a page fault delivered to the guest in the middle of a function (runtime/mmu.cpp).
So a game that maps memory through page tables must not use this; it is off unless the game
asks for it (GUEST_REGISTERS_LOCAL in gcn_add_game()).
"""
import functools
import re

# The registers kept in locals: (local, struct member, C type), each with a bit in a mask.
REGS = ([(f'R{n}', f'c->r[{n}]', 'uint32_t') for n in range(32)] +
        [(f'F{n}', f'c->f[{n}]', 'FPR') for n in range(32)] +
        [(f'P{n}', f'c->ps1[{n}]', 'double') for n in range(32)] +
        [(f'CR{n}', f'c->cr[{n}]', 'uint8_t') for n in range(8)] +
        [(f'Q{n}', f'c->gqr[{n}]', 'uint32_t') for n in range(8)] +
        [('CA', 'c->xer_ca', 'uint8_t'), ('SO', 'c->xer_so', 'uint8_t'), ('CTR', 'c->ctr', 'uint32_t'),
         ('FV', 'c->fprf_v', 'double'), ('FK', 'c->fprf_pending', 'uint8_t')])
BIT = {name: 1 << k for k, (name, _, _) in enumerate(REGS)}

_MEMBER = re.compile(r'c->(?:(?:r|f|ps1|cr|gqr)\[\d+\]|(?:xer_ca|xer_so|ctr|fprf_v|fprf_pending)\b)')
_TO_LOCAL = {member: name for name, member, _ in REGS}
_CRB = re.compile(r'(?<!SET_)CRB\((\d+)\)')
_SET_CRB = re.compile(r'SET_CRB\((\d+), (.*)\);')
_PSQ_LOAD = re.compile(r'psq_load\(c, ea, (\d+), (\d), (\d)\);')
_PSQ_STORE = re.compile(r'psq_store\(c, ea, (\d+), (\d), (\d)\);')
# These take the CPU only for FPSCR, which stays in the struct.
_FPSCR_ONLY = re.compile(r'\b(RND_S|RND_D|FCTIW)\(c, ')
_STRUCT_OK = re.compile(r'\bc->(fpscr|msr|lr)\b')
# Macros that use the CPU without naming it. SET_CR0, CMPS and CMPU have local forms.
_IMPLICIT = re.compile(r'\b(SET_CRB|CRB|SET_OV|GET_CR|SET_CR|GET_XER|SET_XER|RET|EXIT|IRQ_CHECK|IDLE_CHECK)\(')
_CPU = re.compile(r'\bc\b')
_LOCAL = re.compile(r'\b(?:R\d+|F\d+|P\d+|CR\d|Q\d|CA|SO|CTR|FV|FK)\b')
_WRITE = re.compile(r'\b(R\d+|F\d+|P\d+|CR\d|Q\d|CA|SO|CTR|FV|FK)(?:\.[du])? = ')
_GOTO = re.compile(r'goto L_([0-9A-F]{8});')


def _crb(m):
    n = int(m.group(1))
    return f'((CR{n >> 2} >> {3 - (n & 3)}) & 1)'


def _set_crb(m):
    n = int(m.group(1))
    s = 3 - (n & 3)
    return f'CR{n >> 2} = (uint8_t)((CR{n >> 2} & ~{1 << s}) | ((!!({m.group(2)})) << {s}));'


def to_locals(code):
    """`code` with its registers in locals, or None if some of it needs the struct."""
    code = _MEMBER.sub(lambda m: _TO_LOCAL[m.group(0)], code)
    if 'CRB(' in code:
        code = _CRB.sub(_crb, code)
        code = _SET_CRB.sub(_set_crb, code)
    if 'psq_' in code:
        code = _PSQ_LOAD.sub(r'{ PsqPair q = psq_load_pair(ea, \2, Q\3); F\1.d = q.p0; P\1 = q.p1; }', code)
        code = _PSQ_STORE.sub(r'psq_store_pair(ea, F\1.d, P\1, \2, Q\3);', code)
    code = code.replace('SET_CR0(', 'CR0 = LOCAL_CR0(')
    code = code.replace('CMPS(', 'LOCAL_CMPS(').replace('CMPU(', 'LOCAL_CMPU(')
    rest = code
    if 'c->' in code or '(c, ' in code:
        rest = _STRUCT_OK.sub('', _FPSCR_ONLY.sub('(', code))
    if _CPU.search(rest) or _IMPLICIT.search(rest):
        return None
    return code


def _uses(code):
    """(read, written, always written) of a statement on locals, as masks."""
    written = 0
    for m in _WRITE.finditer(code):
        written |= BIT[m.group(1)]
    read = 0
    for m in _LOCAL.finditer(_WRITE.sub(' ', code)):
        read |= BIT[m.group(0)]
    # The compare macros read SO without naming it.
    if 'LOCAL_C' in code:
        read |= BIT['SO']
    if 'CTR--' in code:
        written |= BIT['CTR']
    # A write under a condition may leave the old value there.
    always = 0 if re.search(r'\bif \(', code) else written
    return read, written, always


def _names(mask):
    out = []
    while mask:
        low = mask & -mask
        out.append(REGS[low.bit_length() - 1])
        mask ^= low
    return out


@functools.lru_cache(maxsize=4096)
def spill(mask):
    return ''.join(f'{s} = {n}; ' for n, s, _ in _names(mask))


@functools.lru_cache(maxsize=4096)
def reload(mask):
    return ''.join(f'{n} = {s}; ' for n, s, _ in _names(mask))


class Ins:
    """One guest instruction's C. kind:
      'plain'    code is the translation of an instruction that does not branch
      'barrier'  code works on the struct (a patch; a plain one that needs the struct)
      'branch'   code is made of `cond` and the parts below, on the struct:
                 pre, cond, then `act`: ('goto', L, check) | ('call', stmt, returns) |
                 ('ret',) | ('switch', expr, [labels], stmt), and `other` for a not-taken link."""
    __slots__ = ('pc', 'label', 'note', 'kind', 'code', 'pre', 'cond', 'act', 'other', 'ends')

    def __init__(self, pc, label, note, kind, code='', pre='', cond=None, act=None, other='', ends=False):
        self.pc, self.label, self.note, self.kind, self.code = pc, label, note, kind, code
        self.pre, self.cond, self.act, self.other, self.ends = pre, cond, act, other, ends


def struct_text(x):
    """The C of an instruction on the struct, as the recompiler writes it without locals."""
    if x.kind != 'branch':
        return x.code
    k = x.act[0]
    if k == 'goto':
        body = (x.act[2] + ' ' if x.act[2] else '') + f'goto L_{x.act[1]:08X};'
    elif k == 'call':
        body = x.act[1] + ('' if x.act[2] else ' RET();')
    elif k == 'ret':
        body = 'RET();'
    else:
        _, expr, labels, stmt = x.act
        cases = ' '.join(f'case 0x{t:08X}u: goto L_{t:08X};' for t in labels)
        body = f'switch ({expr}) {{ {cases} default: {stmt} RET(); }}'
    if x.cond is None:
        return x.pre + body
    return x.pre + f'if ({x.cond}) {{ {body} }}' + (f' else {x.other}' if x.other else '')


def localise(body, entries):
    """The function's lines, its registers in locals. `entries` are the addresses it can be
    entered at. Returns (declarations and entry loads, lines)."""
    n = len(body)
    index = {x.pc: k for k, x in enumerate(body)}
    ALL = (1 << len(REGS)) - 1
    code = [None] * n
    gen, kill, wrote = [0] * n, [0] * n, [0] * n   # read before written; surely written; maybe written
    sync = [False] * n                             # the struct is up to date after it
    out_edges = [None] * n
    for k, x in enumerate(body):
        succ = []
        if x.kind == 'plain':
            t = to_locals(x.code)
            if t is None:
                x.kind = 'barrier'
            else:
                code[k] = t
                gen[k], wrote[k], kill[k] = _uses(t)
        if x.kind == 'barrier':
            sync[k] = True
            succ += [index[int(t, 16)] for t in _GOTO.findall(x.code)]
        elif x.kind == 'branch':
            pre, cond = to_locals(x.pre), to_locals(x.cond or '')
            r0, w0, a0 = _uses(pre)
            r1, _, _ = _uses(cond)
            gen[k], wrote[k], kill[k] = r0 | (r1 & ~a0), w0, a0
            if x.act[0] == 'goto':
                succ.append(index[x.act[1]])
            elif x.act[0] == 'switch':
                gen[k] |= _uses(to_locals(x.act[1]))[0]
                succ += [index[t] for t in x.act[2]]
        if not x.ends and k + 1 < n:
            succ.append(k + 1)
        out_edges[k] = succ

    # Forward: what may differ from the struct before each instruction.
    dirty = [0] * n
    work = list(range(n - 1, -1, -1))   # popped in order
    while work:
        k = work.pop()
        if sync[k]:
            after = 0
        else:
            after = dirty[k] | wrote[k]
        x = body[k]
        for s in out_edges[k]:
            v = after
            # A call that returns leaves the struct and the locals the same.
            if x.kind == 'branch' and x.act[0] == 'call' and x.act[2] and x.cond is None:
                v = 0
            if v & ~dirty[s]:
                dirty[s] |= v
                work.append(s)

    # Backward: what is used later before it is set. A spill uses what it stores.
    live = [0] * n
    work = list(range(n))
    preds = [[] for _ in range(n)]
    for k in range(n):
        for s in out_edges[k]:
            preds[s].append(k)

    def live_after(k):
        v = 0
        for s in out_edges[k]:
            v |= live[s]
        return v

    while work:
        k = work.pop()
        x = body[k]
        after = live_after(k)
        d = dirty[k] | wrote[k]
        if sync[k]:
            v = dirty[k]                     # everything live after it is loaded again
        elif x.kind == 'branch':
            if x.act[0] == 'call' and x.cond is None:
                v = d                        # likewise
            else:
                v = after | d                # a taken branch may poll, call or return
            v = gen[k] | (v & ~kill[k])
        else:
            v = gen[k] | (after & ~kill[k])
        if v != live[k]:
            live[k] = v
            work.extend(preds[k])

    lines = []
    used = 0
    for k, x in enumerate(body):
        if x.label:
            lines.append(f'L_{x.pc:08X}:')
        after = live_after(k)
        d = dirty[k] | wrote[k]
        if sync[k]:
            used |= dirty[k] | after
            back = reload(after)
            c = _GOTO.sub(lambda m: '{ ' + reload(live[index[int(m.group(1), 16)]]) + m.group(0) + ' }', x.code)
            t = f'{spill(dirty[k])}{c} {back}'
        elif x.kind == 'plain':
            t = code[k]
            used |= gen[k] | wrote[k]
        else:
            used |= gen[k] | wrote[k] | d | after
            sp = spill(d)
            a = x.act
            if a[0] == 'goto':
                to = live[index[a[1]]]
                used |= to
                if a[2] == 'IDLE_CHECK();':
                    b = f'{sp}idle_hint(c); {reload(to)}goto L_{a[1]:08X};'
                elif a[2]:
                    b = f'if (IRQ_DUE()) {{ {sp}irq_poll(c); {reload(to)}}} goto L_{a[1]:08X};'
                else:
                    b = f'goto L_{a[1]:08X};'
            elif a[0] == 'call':
                b = sp + a[1] + (' ' + reload(after) if a[2] else ' RET();')
            elif a[0] == 'ret':
                b = sp + 'RET();'
            else:
                cases = ' '.join(f'case 0x{t:08X}u: goto L_{t:08X};' for t in a[2])
                b = f'switch ({to_locals(a[1])}) {{ {cases} default: {sp}{a[3]} RET(); }}'
            pre = to_locals(x.pre)
            if x.cond is None:
                t = pre + b
            else:
                t = pre + f'if ({to_locals(x.cond)}) {{ {b} }}' + (f' else {x.other}' if x.other else '')
        lines.append('\t' + (f'/* {x.note} */ ' if x.note else '') + t.rstrip())

    first = 0
    for e in entries:
        first |= live[index[e]]
    head = []
    by_type = {}
    for name, _, ty in _names(used & ALL):
        by_type.setdefault(ty, []).append(name)
    for ty, names in by_type.items():
        head.append(f'\t{ty} {", ".join(names)};')
    if first:
        head.append('\t' + reload(first).rstrip())
    return head, lines
