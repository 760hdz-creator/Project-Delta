"""Map the DSOUND entry points other code calls to the library methods behind them (dev tool, reads data only).

Usage: python -I tools/ds_map.py <default.xbe> <out/lifted> <oovpa scan output>
For each DSOUND function called from outside the DSOUND section, follows `jmp` thunks and direct calls (3 levels)
and prints the signature names found on the way. Names the scan marks AMBIGUOUS or SHARED are shown with '?'.
"""
import collections
import glob
import os
import re
import sys

import capstone

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from xbedis import Xbe  # noqa: E402


def main():
    xbe = Xbe(sys.argv[1])
    sec = {n: (va, va + vs) for n, va, vs, raw, rs in xbe.sections}
    lo, hi = sec["DSOUND"]
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True

    names = collections.defaultdict(set)
    for line in open(sys.argv[3], encoding="utf-8"):
        p = line.rstrip("\n").split("\t")
        if len(p) >= 2 and p[0][:1].isalnum():
            unsure = len(p) > 4 and ("AMBIGUOUS" in p[4] or "SHARED" in p[4])
            names[int(p[0], 16)].add(p[1] + ("?" if unsure else ""))

    callers = collections.defaultdict(set)
    cur = None
    for fn in glob.glob(os.path.join(sys.argv[2], "f_*.c")):
        for line in open(fn, encoding="latin-1"):
            m = re.match(r"(?:static )?(?:__attribute__\(\(noinline\)\) )?void (?:b_)?f_([0-9A-F]{8})\(", line)
            if m:
                cur = int(m.group(1), 16)
                continue
            if cur is None or lo <= cur < hi:
                continue
            for t in re.findall(r"f_([0-9A-F]{8})\(c\)", line):
                t = int(t, 16)
                if lo <= t < hi:
                    callers[t].add(next((n for n, (a, b) in sec.items() if a <= cur < b and n != ".rdata"), "?"))

    def body(va, limit=80):
        out = []
        for ins in md.disasm(xbe.read(va, 0x400), va):
            out.append(ins)
            if ins.mnemonic in ("ret", "jmp") or len(out) >= limit:
                break
        return out

    def label(va):
        n = names.get(va)
        return f"{va:06X}" + (f" [{' / '.join(sorted(n))}]" if n else "")

    def walk(va, depth, seen):
        if depth > 3 or va in seen:
            return []
        seen.add(va)
        res = []
        for ins in body(va):
            if ins.mnemonic in ("call", "jmp") and ins.operands and ins.operands[0].type == capstone.x86.X86_OP_IMM:
                t = ins.operands[0].imm & 0xFFFFFFFF
                if lo <= t < hi and t != va:
                    res.append((depth, t))
                    res += walk(t, depth + 1, seen)
        return res

    for e in sorted(callers):
        print(f"{label(e)}  <- {','.join(sorted(callers[e]))}")
        for depth, t in walk(e, 1, set()):
            if names.get(t):
                print(f"    {'  ' * depth}{label(t)}")


if __name__ == "__main__":
    main()
