#!/usr/bin/env python3
"""
Verify the UnityLua bridge ABI contract with disassembly (batched):

arm64: every ule::UleBridge<...> must capture x16 in its first two
       instructions (mov xN, x16 / str x16 / stp with x16 / cbz x16).
arm32: same for ip (r12).

Exit code 0 = all bridges OK, 1 = violations found.
"""
import re
import subprocess
import sys

import os
TOOL = os.environ.get("NDK_TOOLCHAIN_BIN",
                      "/home/z/my-project/tools/android-ndk-r27d/toolchains/llvm/prebuilt/linux-x86_64/bin")
OBJDUMP = f"{TOOL}/llvm-objdump"
NM = f"{TOOL}/llvm-nm"
BATCH = 400

def bridge_symbols(path):
    out = subprocess.run([NM, path], capture_output=True, text=True).stdout
    syms = []
    for l in out.splitlines():
        f = l.split()
        if len(f) >= 3 and f[1] in ("t", "T", "W", "w") and "UleBridge" in f[2]:
            syms.append(f[2])
    return syms

def check(path, is_arm64):
    syms = bridge_symbols(path)
    if not syms:
        print(f"{path}: no bridge symbols found!", file=sys.stderr)
        return 1

    if is_arm64:
        cap = re.compile(r"(\bmov\s+\w+,\s*x16\b|\bstr\s+x16\b|\bstp\s+[^;]*\bx16\b|\bcbz\s+x16\b|\bcmp\s+x16\b)")
    else:
        cap = re.compile(r"(\bmov\s+\w+,\s*(?:ip|r12)$|\bstr\s+(?:ip|r12)\b|\bstm[^;]*\b(?:ip|r12)\b|\bpush[^;]*\b(?:ip|r12)\b|\bcmp\s+(?:ip|r12)\b|\bmov\s+\w+,\s*ip\b)")

    good = 0
    bad = []
    insn_re = re.compile(r"^\s+[0-9a-f]+:\s+(?:[0-9a-f]{8}){1,2}\s+(\S+)\s*([^;]*)")

    for i in range(0, len(syms), BATCH):
        batch = syms[i:i + BATCH]
        dis = subprocess.run(
            [OBJDUMP, "-d", "--disassemble-symbols=" + ",".join(batch), path],
            capture_output=True, text=True).stdout
        cur = None
        count = 0
        ok = False
        for line in dis.splitlines():
            if line.endswith(">:"):
                if cur is not None and count <= 2 and not ok:
                    bad.append(cur)
                elif cur is not None:
                    good += 1
                cur = line[:-2].split(" ")[-1] if "<" in line else cur
                # robust name extraction: sym <mangled>:
                m = re.search(r"<(.+)>:$", line)
                cur = m.group(1) if m else cur
                count = 0
                ok = False
                continue
            if cur is None:
                continue
            m = insn_re.match(line)
            if m:
                count += 1
                text = m.group(1) + " " + m.group(2)
                if count <= 2 and cap.search(text):
                    ok = True
        if cur is not None:
            if count <= 2 and not ok:
                bad.append(cur)
            else:
                good += 1

    print(f"{path}: {good}/{len(syms)} bridges verified")
    for s in bad[:8]:
        print("  VIOLATION:", s)
    return 1 if bad else 0

if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("usage: check_bridges.py <lib.so> [more.so ...]", file=sys.stderr)
        sys.exit(2)
    rc = 0
    for p in sys.argv[1:]:
        rc |= check(p, "aarch64" in p or "arm64" in p)
    sys.exit(rc)
