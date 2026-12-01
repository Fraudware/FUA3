import os, sys, random
sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..')))
import a64

G = a64.G
def gen(w):
    return a64.fast_simd(G(True, w))

cands = []

def add(w):
    cands.append(w & 0xFFFFFFFF)

# TBL / TBX
for Q in (0, 1):
    for tbx in (0, 1):
        for ln in range(4):
            for rn in (0, 1, 3, 15, 29, 30, 31):
                for rm in (0, 2, 31):
                    for rd in (0, 5, 31):
                        add(0x0E000000 | (Q << 30) | (tbx << 12) | (ln << 13) |
                            (rm << 16) | (rn << 5) | rd)
# UZP / TRN / ZIP
for Q in (0, 1):
    for size in range(4):
        for op in range(8):
            for part in (0, 1):
                for rn in (0, 1, 31):
                    for rm in (2, 31):
                        for rd in (0, 7):
                            add(0x0E000800 | (Q << 30) | (size << 22) |
                                ((op & 3) | (part << 2)) << 12 |
                                (rm << 16) | (rn << 5) | rd)
# EXT
for Q in (0, 1):
    for imm4 in range(16):
        for rn in (0, 3, 31):
            for rm in (1, 31):
                for rd in (0, 4):
                    add(0x2E000000 | (Q << 30) | (imm4 << 11) |
                        (rm << 16) | (rn << 5) | rd)
# shift by immediate (vector)
for Q in (0, 1):
    for U in (0, 1):
        for immh in range(1, 16):
            for immb in range(8):
                for rn in (0, 31):
                    add(0x0F000400 | (Q << 30) | (U << 29) | (immh << 19) |
                        (immb << 16) | (3 << 11) | (rn << 5) | 5)
# modified immediate
for Q in (0, 1):
    for op in (0, 1):
        for cmode in range(16):
            for imm8 in (0, 1, 2, 0x3F, 0x40, 0x41, 0x7F, 0x80, 0xAB, 0xFF):
                add(0x0F000400 | (Q << 30) | (op << 29) | (cmode << 12) |
                    (((imm8 >> 5) & 7) << 16) | ((imm8 & 31) << 5) | 6)
# a few with o2 = 1 (must be rejected)
for Q in (0, 1):
    for cmode in range(16):
        add(0x0F000400 | (Q << 30) | (cmode << 12) | (1 << 11) | 6)

# well-known encodings
for w in (0x4E023820,   # ZIP1 V0.16B,V1.16B,V2.16B
          0x4E027820,   # ZIP2
          0x0E021820,   # UZP1
          0x4E025820,   # TRN1
          0x6E023820,   # ZIP1 .2D?
          0x4E000000,   # TBL V0.16B,{V0},V0.16B
          0x4E002000,   # TBL 1 reg
          0x6E000000,   # TBX
          0x6E0F0020,   # TBL 4 regs wrap
          0x6E000400,   # EXT V0.16B,V0.16B,V0.16B,#0
          0x2E000400,   # EXT 8B;#0
          0x6E001C00,   # EXT #28? (reject-ish)
          0x4F00A400,   # MOVI V0.4S,#0x40? 
          0x4F00E400,   # MOVI .2D #0
          0x2F00E400,   # MOVI .1D #0
          0x6F00E400,   # MOVI .2D #0
          0x0F00F400,   # FMOV .4S,#?
          0x4F00F400,   # FMOV .2D
          0x2F00F400,   # FMOV .1D (reject)
          0x4F010400,   # ORR .4S imm
          0x0F010400,   # ORR .2S?
          0x6F010400,   # ORR .2D
          0x4F01B400,   # BIC
          0x4F02A400,   # MOVI .4S #0x40<<8
          0x2F02A400,   # MOVI .2S
          0x4F024400,   # MOVI .8H?
          0x4F02C400,   # MOVI .2D bitmask
          0x4F03F400,   # FMOV .2D
          0x0F0A0400,   # SHL V0.2S,#20? 
          0x4F0A0400,   # SHL V0.4S
          0x4F140400,   # SSHLL? no
          0x0F140400,   # SSHLL V0.8H,V0.8B,#0 = SXTL
          0x4F140400,   # SSHLL2
          0x2F140400,   # USHLL .8H
          0x6F140400,   # USHLL2
          0x4F000400,   # SSHR .4S? imm
          0x6F000400,   # USHR .2D #64?
          ):
    add(w)

# ---- S2: scalar by-element FMUL/FMLA/FMLS, scalar DUP, scalar SCVTF/UCVTF (+ near misses)
for U in (0, 1):
    for size in range(4):
        for op in (1, 5, 9, 2, 0):
            for L in (0, 1):
                for H in (0, 1):
                    for M in (0, 1):
                        add(0x5F000000 | (U << 29) | (size << 22) | (L << 21) | (M << 20) |
                            (3 << 16) | (op << 12) | (H << 11) | (7 << 5) | 5)
for imm5 in range(32):
    for rn in (0, 9, 31):
        for rd in (0, 9, 31):
            add(0x5E000400 | (imm5 << 16) | (rn << 5) | rd)
            add(0x7E000400 | (imm5 << 16) | (rn << 5) | rd)   # must not be claimed
for U in (0, 1):
    for size in range(4):
        for op in (0x1D, 0x1C, 0x1B, 0x3D):
            for rn in (0, 9, 31):
                for rd in (0, 9, 31):
                    add(0x5E200800 | (U << 29) | (size << 22) | (op << 12) | (rn << 5) | rd)
# ---- S3: structure load/store, single element / replicate
LDST = []
for Q in (0, 1):
  for post in (0, 1):
    for L in (0, 1):
      for R in (0, 1):
        for op in range(8):
          for S in (0, 1):
            for size in range(4):
              for rn, rm, rt in ((0, 31, 3), (7, 2, 7), (31, 31, 1), (5, 5, 6), (3, 31, 31), (4, 9, 4)):
                w = (0x0D000000 | (Q << 30) | (post << 23) | (L << 22) | (R << 21) | (rm << 16) |
                     (op << 13) | (S << 12) | (size << 10) | (rn << 5) | rt)
                if not post: w &= ~(31 << 16)
                add(w)
                LDST.append(w & 0xFFFFFFFF)
LDST = set(LDST)
accepted = []
for w in cands:
    e = gen(w)
    if e:
        accepted.append((w, e))

print('candidates', len(cands), 'accepted', len(accepted))
import os
_step = int(os.environ.get('STEP', '1'))
if _step > 1:
    accepted = accepted[::_step]

HERE = os.path.dirname(os.path.abspath(__file__))
lines = []
lines.append('#include <stdio.h>')
lines.append('#include <string.h>')
lines.append('#include "cpu.h"')
lines.append('#include "cpu_helpers.c"')
lines.append('static u64 rs;')
lines.append('static u32 rnd(void){ rs^=rs<<13; rs^=rs>>7; rs^=rs<<17; return (u32)(rs>>16); }')
lines.append('static u8 M1[65536], M2[65536];')
lines.append('static int fails=0, undef=0, cases=0; static CPU c1, c2;')
for idx, (w, e) in enumerate(accepted):
    rd = w & 31
    rn = (w >> 5) & 31
    hs = '0x%08Xu' % w
    ls = w in LDST
    lines.append('static void t%d(void){ int k; { int rep; for(rep=0;rep<12;rep++){' % idx)
    lines.append('    memset(&c1,0,sizeof c1); rs=0x9E3779B97F4A7C15ull^%dull^((u64)rep*0xD1B54A32D192ED03ull);' % w)
    lines.append('    for(k=0;k<32;k++){ int j; for(j=0;j<16;j++) c1.v[k].b[j]=(u8)rnd(); c1.x[k]=((u64)rnd()<<32)|rnd(); }')
    lines.append('    for(k=0;k<65536;k++) M1[k]=(u8)rnd();')
    if ls:   # base inside the buffer, aligned on even reps, unaligned on odd
        lines.append('    c1.x[%d]=256+(rnd()%%0xE000); if(!(rep&1)) c1.x[%d]&=~15ull;' % (rn, rn))
        rm = (w >> 16) & 31
        if rm != 31 and rm != rn: lines.append('    c1.x[%d]=rnd()%%0x400;' % rm)
    lines.append('    c2=c1; memcpy(M2,M1,sizeof M1);')
    lines.append('    { int ok=swr_simd(&c1,M1,' + hs + ');')
    lines.append('      if(!ok){ undef++; printf("ACCEPT-UNDEF ' + hs + '\\n"); }')
    lines.append('      else { cases++;')
    lines.append('        { CPU* c=&c2; u8* M=M2; %s }' % e)
    lines.append('        if(memcmp(c1.v,c2.v,sizeof c1.v)||memcmp(c1.x,c2.x,sizeof c1.x)||memcmp(M1,M2,sizeof M1)){')
    lines.append('          fails++; printf("FAIL ' + hs + '\\n");')
    lines.append('          printf("  got "); for(k=0;k<16;k++) printf("%%02X",c2.v[%d].b[k]); printf("\\n");' % rd)
    lines.append('          printf("  exp "); for(k=0;k<16;k++) printf("%%02X",c1.v[%d].b[k]); printf("\\n");' % rd)
    lines.append('        } } } } } }')
lines.append('int main(void){'); lines.extend('  t%d();' % i for i in range(len(accepted)))
lines.append('  printf("cases=%d undef=%d fails=%d\\n",cases,undef,fails);')
lines.append('  return fails!=0 || undef!=0;')
lines.append('}')
src = '\n'.join(lines)
open(os.path.join(HERE, 'simd_diff.c'), 'w').write(src)
print('wrote c', os.path.join(HERE, 'simd_diff.c'))
