#!/usr/bin/env python3
"""Guest registers in C locals (recomp/regs.py) against the same code on the CPU struct.

    regs_test.py <C compiler> [functions] [seed]

Makes random functions out of real translations (recomp/ppc.py): integer, compare, float and
paired-single instructions, loads and stores, branches both ways, counted loops, calls,
conditional calls and returns, jump tables, indirect calls, early exits, and statements that
are handed the CPU, as a game's patches are. Each is compiled twice, with its registers in
the struct and in locals, and run from the same random states. Every call, poll and patch
hashes the whole CPU struct and changes some of it; the hashes, the struct at the end and
memory must be the same. It needs no game and takes a few seconds.
"""
import os
import random
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'recomp'))
import ppc  # noqa: E402
import regs  # noqa: E402

BASE = 0x80001000
FIXED = (1, 2, 13)   # point into the test's memory; nothing writes them


def op(o, d, a, imm):
    return o << 26 | d << 21 | a << 16 | (imm & 0xFFFF)


def xform(o, d, a, b, xo, rc=0):
    return o << 26 | d << 21 | a << 16 | b << 11 | xo << 1 | rc


def aform(o, d, a, b, c, xo, rc=0):
    return o << 26 | d << 21 | a << 16 | b << 11 | c << 6 | xo << 1 | rc


def instruction(r, floats):
    """A random instruction word that does not branch; mostly float ones if `floats`."""
    few = r.random() < 0.7   # mostly a few registers, so that values are used again
    g = lambda: r.choice([n for n in (range(3, 9) if few else range(32)) if n not in FIXED])
    f = lambda: r.randrange(0, 6) if few else r.randrange(32)
    base, d = r.choice(FIXED), r.randrange(-64, 64) * 8
    k = r.choice((13, 13, 14, 15, 15, 16, 17, 19, 19)) if floats and r.random() < 0.9 else r.randrange(20)
    if k == 0:
        return op(r.choice((14, 15, 12, 13, 8, 7)), g(), g(), r.randrange(65536))
    if k == 1:
        return op(r.choice((24, 25, 26, 27, 28, 29)), g(), g(), r.randrange(65536))
    if k in (2, 3):
        return op(r.choice((32, 34, 40, 42, 36, 38, 44)), g(), base, d)
    if k == 4:
        return aform(r.choice((20, 21)), g(), g(), r.randrange(32), r.randrange(32), r.randrange(32), r.randrange(2))
    if k in (5, 6):
        return xform(31, g(), g(), g(), r.choice((266, 40, 10, 138, 202, 8, 136, 235, 75, 11, 491, 459, 266 + 512, 104 + 512)),
                     r.randrange(2))
    if k == 7:
        return xform(31, g(), g(), g(), r.choice((28, 444, 316, 124, 24, 536, 792, 824, 26, 954, 922)), r.randrange(2))
    if k in (8, 9):
        return op(r.choice((10, 11)), r.randrange(8) << 2, g(), r.randrange(65536))
    if k == 10:
        return xform(31, r.randrange(8) << 2, g(), g(), r.choice((0, 32)))
    if k == 11:
        return r.choice((xform(19, r.randrange(32), r.randrange(32), r.randrange(32),
                               r.choice((257, 449, 193, 225, 33, 289, 129, 417))),
                         xform(19, r.randrange(8) << 2, r.randrange(8) << 2, 0, 0),
                         xform(31, g(), 0, 0, 19), 31 << 26 | g() << 21 | r.randrange(256) << 12 | 144 << 1))
    if k == 12:
        spr = r.choice((8, 9, 1, 912 + r.randrange(2)))   # lr, ctr, xer and two of the GQRs, read
        if r.random() < 0.6 or spr >= 912:
            return xform(31, g(), spr & 31, spr >> 5, 339)
        return xform(31, g(), spr & 31, spr >> 5, 467)
    if k == 13:
        return op(r.choice((48, 50, 52, 54)), f(), base, d)
    if k == 14:
        w = r.choice((56, 60)) << 26 | f() << 21 | base << 16 | r.randrange(2) << 15 | r.randrange(2) << 12
        return w | (r.randrange(-32, 32) * 8 & 0xFFF)
    if k == 15:
        return aform(59, f(), f(), f(), f(), r.choice((20, 21, 25, 28, 29, 30, 31)), r.randrange(2))
    if k == 16:
        return aform(63, f(), f(), f(), f(), r.choice((20, 21, 25, 28, 29, 30, 31, 23)))
    if k == 17:
        return xform(63, f(), 0, f(), r.choice((12, 14, 15, 72, 40, 264, 583)))
    if k == 18:
        return xform(r.choice((63, 4)), r.randrange(8) << 2, f(), f(), 0)
    return aform(4, f(), f(), f(), f(), r.choice((20, 21, 25, 28, 29, 30, 31, 10, 11, 12, 13, 14, 15, 23)))


def function(r, addr):
    n = r.randrange(6, 70)
    pcs = [addr + 4 * k for k in range(n)]
    entries = [addr] + ([r.choice(pcs)] if r.random() < 0.15 else [])
    body, labels = [], set(entries)
    floats = r.random() < 0.5
    calm = 0.3 if floats else 1.0   # fewer calls and branches between them
    for pc in pcs:
        k = r.random() / calm
        cond = r.choice((None, f'(CRB({r.randrange(32)}))', f'(!CRB({r.randrange(32)}))'))
        pre = ''
        if r.random() < 0.3:
            pre, cond = 'c->ctr--; ', r.choice(('(c->ctr != 0)', '(c->ctr == 0)', '(c->ctr != 0) && (!CRB(2))'))
        link = f'c->lr = 0x{pc + 4:08X}u;'
        kw = dict(kind='plain')
        if k < 0.10:
            t = r.choice(pcs)
            labels.add(t)
            check = r.choice(('IRQ_CHECK();', 'IRQ_CHECK();', 'IDLE_CHECK();')) if t <= pc else ''
            kw = dict(kind='branch', pre=pre, cond=cond, act=('goto', t, check), ends=not cond)
        elif k < 0.15:
            kw = dict(kind='branch', pre=pre, cond=cond, act=('call', f'{link} callee(c);', True), other=link if cond else '')
        elif k < 0.17:
            kw = dict(kind='branch', pre=pre, cond=cond, act=('call', '{ uint32_t t = c->ctr; ' + link + ' call_indirect(c, t); }', True))
        elif k < 0.18 and cond:
            kw = dict(kind='branch', pre=pre, cond=cond, act=('ret',), ends=False)
        elif k < 0.19 and cond:
            kw = dict(kind='branch', pre=pre, cond=cond, act=('call', 'callee(c);', False), ends=False)
        elif k < 0.20:
            ts = sorted(r.sample(pcs, min(3, n)))
            # Not backwards: a jump table takes no poll, so a loop of them would not end.
            ts = [t for t in ts if t > pc]
            if ts:
                labels.update(ts)
                kw = dict(kind='branch', pre='', cond=r.choice((None, '(CRB(1))')),
                          act=('switch', '(c->ctr & 3) * 4 + 0x%08Xu' % ts[0], ts, 'call_indirect(c, c->ctr);'))
                kw['ends'] = not kw['cond']
        elif k < 0.22:
            kw = dict(kind='barrier', code='{ c->r[5] = c->r[6] + LD32(c->r[1]); callee(c); }')
        elif k < 0.23:
            t = r.choice([p for p in pcs if p > pc] or [None])
            if t:
                labels.add(t)
                kw = dict(kind='barrier', code=f'{{ if ((!CRB(2))) {{ callee(c); goto L_{t:08X}; }} }}')
        if kw['kind'] == 'plain':
            while True:
                try:
                    kw['code'] = ppc.translate(pc, instruction(r, floats))
                    break
                except ppc.Unimpl:
                    pass
        body.append(kw)
    out = [regs.Ins(pc, pc in labels, f'{pc:08X}', **kw) for pc, kw in zip(pcs, body)]
    if not out[-1].ends:
        out.append(regs.Ins(addr + 4 * n, False, None, 'barrier', code='RET();', ends=True))
    return entries, out


RUNTIME = r'''
#include "recomp.h"
#include <stdio.h>
#include <stdlib.h>
static uint8_t ram[0x4000];
uint8_t* const g_mem = ram;
uint8_t g_gp_buf[64]; uint32_t g_gp_len;
void gp_flush_line(void) { g_gp_len = 0; }
uint32_t vm_translate(uint32_t ea, int w) { (void)ea; (void)w; abort(); }
uint32_t mmio_read32(uint32_t a) { (void)a; abort(); }
uint16_t mmio_read16(uint32_t a) { (void)a; abort(); }
uint8_t mmio_read8(uint32_t a) { (void)a; abort(); }
void mmio_write32(uint32_t a, uint32_t v) { (void)a; (void)v; abort(); }
void mmio_write16(uint32_t a, uint16_t v) { (void)a; (void)v; abort(); }
void mmio_write8(uint32_t a, uint8_t v) { (void)a; (void)v; abort(); }
volatile uint64_t g_vcount, g_vlimit;
static jmp_buf out; static int fuel; static uint64_t trace, rnd;
static uint64_t next(void) { rnd ^= rnd << 13; rnd ^= rnd >> 7; rnd ^= rnd << 17; return rnd; }
static void mix(uint64_t v) { trace = (trace ^ v) * 0x9E3779B97F4A7C15ull; trace ^= trace >> 29; }
static uint64_t dbits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static void observe(const CPU* c) {
    for (int i = 0; i < 32; i++) { mix(c->r[i]); mix(dbits(c->f[i].d)); mix(dbits(c->ps1[i])); }
    for (int i = 0; i < 8; i++) { mix(c->cr[i]); mix(c->gqr[i]); }
    mix(c->xer_ca); mix(c->xer_so); mix(c->xer_ov); mix(c->xer_bc); mix(c->lr); mix(c->ctr); mix(c->fpscr);
    mix(dbits(c->fprf_v)); mix(c->fprf_pending);
}
static void disturb(CPU* c) {
    const uint64_t r = next();
    const int g = 3 + r % 6, f = (r >> 8) % 6;
    c->r[g] = (uint32_t)(r >> 32);
    c->f[f].d = (double)(float)((int)(r >> 40) % 1000) / 8.0;
    c->ps1[f] = c->f[f].d * 3.0;
    c->cr[(r >> 16) & 7] = 1 << ((r >> 20) & 3);
    c->xer_ca = (r >> 24) & 1;
    if ((r >> 25 & 7) == 0) c->xer_so ^= 1;
    if ((r >> 28 & 3) == 0) c->ctr = (r >> 30) & 7;
    if ((r >> 33 & 7) == 0) c->gqr[r >> 36 & 1] = (uint32_t)(r >> 37 & 7) * 0x00010001u | 0x04000400u;
}
void callee(CPU* c) { observe(c); disturb(c); if (--fuel < 0) longjmp(out, 1); }
void call_indirect(CPU* c, uint32_t a) { mix(a); callee(c); }
void irq_poll(CPU* c) { g_vlimit = g_vcount + next() % 5; callee(c); }
void idle_hint(CPU* c) { mix(77); callee(c); }
uint32_t hle_mfspr(CPU* c, uint32_t n) { (void)c; return n; }
void hle_mtspr(CPU* c, uint32_t n, uint32_t v) { (void)c; mix(n + v); }
int nan_seen;
typedef void (*Fn)(CPU*, uint32_t);
extern const Fn in_struct[], in_locals[]; extern const uint32_t entry[]; extern const int cases;
static uint64_t run(Fn f, uint32_t e, uint64_t seed) {
    static CPU c;
    memset(&c, 0, sizeof c);
    nan_seen = 0;
    rnd = seed; trace = 1; fuel = 60; g_vcount = 0; g_vlimit = seed % 7;
    for (int i = 0; i < 0x4000; i += 4) { float x = (float)((int)(next() % 4096) - 2048) / 16.0f; uint32_t u; memcpy(&u, &x, 4); u = GCN_BSWAP32(u); memcpy(ram + i, &u, 4); }
    for (int i = 0; i < 32; i++) {
        c.r[i] = (uint32_t)next();
        c.f[i].d = (double)(float)((int)(next() % 2000) - 1000) / 4.0;
        c.ps1[i] = next() % 5 ? c.f[i].d * 0.5 : 0.1 * (double)i;
    }
    c.r[1] = 0x80001000u; c.r[2] = 0x80001800u; c.r[13] = 0x80002000u;
    for (int i = 0; i < 8; i++) c.cr[i] = 1 << (next() & 3);
    c.gqr[1] = 0x06070607u; c.ctr = next() % 9; c.xer_so = next() & 1; c.xer_ca = next() & 1; c.fpscr = next() & 4;
    if (!setjmp(out)) f(&c, e);
    observe(&c);
    for (int i = 0; i < 0x4000; i += 8) { uint64_t v; memcpy(&v, ram + i, 8); mix(v); }
    return nan_seen ? 0 : trace;
}
int main(void) {
    int bad = 0; long runs = 0, nans = 0;
    for (int k = 0; k < cases; k++)
        for (uint64_t s = 1; s <= 200; s++, runs++) {
            const uint64_t seed = s * 0x1234567ull + k + 1;
            const uint64_t a = run(in_struct[k], entry[k], seed), b = run(in_locals[k], entry[k], seed);
            if (a == b) { nans += a == 0; continue; }
            if (bad++ < 10) fprintf(stderr, "FAIL entry %08X seed %llX\n", entry[k], (unsigned long long)seed);
            break;
        }
    printf("regs_test: %d entries, %ld runs (%ld left out: NaN), %d entries differ\n", cases, runs, nans, bad);
    return bad != 0;
}
'''


def main():
    cc = sys.argv[1]
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 400
    r = random.Random(int(sys.argv[3]) if len(sys.argv) > 3 else 221)
    c = ['#include "recomp.h"', 'void callee(CPU* c);', 'extern int nan_seen;',
         # The sign of a NaN result is the C compiler's choice (the order of the operands), so a
         # run that makes one is not compared.
         'static inline double seen(double d) { if (d != d) nan_seen = 1; return d; }',
         '#define RND_S(c, x) seen(RND_S(c, x))', '#define RND_D(c, x) seen(RND_D(c, x))']
    table = []
    for k in range(count):
        addr = BASE + k * 0x1000
        entries, body = function(r, addr)
        for form in ('S', 'L'):
            if form == 'S':
                head, lines = [], []
                for x in body:
                    if x.label:
                        lines.append(f'L_{x.pc:08X}:')
                    lines.append('\t' + regs.struct_text(x))
            else:
                head, lines = regs.localise(body, entries)
            c.append(f'void {form}_{k}(CPU* c, uint32_t entry) {{')
            c += head + ['\tswitch (entry) {'] + [f'\tcase 0x{e:08X}u: goto L_{e:08X};' for e in dict.fromkeys(entries)] + ['\t}']
            c += lines + ['}']
        table += [(k, e) for e in dict.fromkeys(entries)]
    c.append('typedef void (*Fn)(CPU*, uint32_t);')
    for form, name in (('S', 'in_struct'), ('L', 'in_locals')):
        c.append(f'const Fn {name}[] = {{' + ', '.join(f'{form}_{k}' for k, _ in table) + '};')
    c.append('const uint32_t entry[] = {' + ', '.join(f'0x{e:08X}u' for _, e in table) + '};')
    c.append(f'const int cases = {len(table)};')
    with tempfile.TemporaryDirectory() as d:
        open(os.path.join(d, 'funcs.c'), 'w').write('\n'.join(c) + '\n')
        open(os.path.join(d, 'main.c'), 'w').write(RUNTIME)
        exe = os.path.join(d, 'regs_test.exe')
        rt = os.path.abspath(os.path.join(HERE, '..', 'runtime'))
        flags = ['-O2', '-fno-strict-aliasing', '-fwrapv', '-ffp-contract=off', '-w', '-I' + rt]
        subprocess.run([cc, '-x', 'c++', '-std=c++17', *flags, '-c', os.path.join(rt, 'psq_tables.cpp'),
                        os.path.join(rt, 'mem.cpp')], cwd=d, check=True)
        subprocess.run([cc, '-std=gnu11', *flags, '-DGCN_GENERATED_CODE', 'funcs.c', 'main.c', 'psq_tables.o', 'mem.o',
                        '-o', exe, '-lm'], cwd=d, check=True)
        sys.exit(subprocess.run([exe]).returncode)


if __name__ == '__main__':
    main()
