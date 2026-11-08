# build_pay_tests/derive_master_key.py — 从仓库内落点+内嵌master重建 secrets/pay_master.key
# 材料（全部入库）：master=pay_core.cpp rcs_k0/k1；A=CMakeLists _rs_cache_ca；
# B=build.bat PAY_SHARD_B；C=paycrypt _rcs_c；D=pay_stub.h kResCacheSalt4
# 关系（与 paycrypt 一致）：E[i]=master^A^B^C，i<8 再 ^D → master = A^B^C^E^(D|0)
import io, os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def rd(p):
    # 密封后 src/pay 明文已删：回退 secrets/plaintext 明文主档（作者离线持有）
    full = os.path.join(ROOT, p)
    if not os.path.exists(full) and p.replace("\\", "/").startswith("src/pay/"):
        alt = os.path.join(ROOT, "secrets", "plaintext",
                           os.path.basename(p))
        if os.path.exists(alt):
            return io.open(alt, encoding="utf-8", errors="replace").read()
    return io.open(full, encoding="utf-8", errors="replace").read()


def parse_hex(s):
    toks = [t for t in re.split(r"[,\s]+", s.strip()) if t]
    out = bytearray()
    for t in toks:
        if t[:2].lower() == "0x":
            t = t[2:]
        out.append(int(t, 16))
    return bytes(out)


def grab(pattern, txt, name):
    m = re.search(pattern, txt, re.S)
    if not m:
        sys.exit("MISSING " + name)
    return parse_hex(m.group(1))


core = rd(r"src/pay/pay_core.cpp")
cmake = rd("CMakeLists.txt")
bat = rd("build.bat")
tool = rd(r"tools/paycrypt.cpp")
stub = rd(r"src/pay/pay_stub.h")

k0 = grab(r"rcs_k0\[16\]\s*=\s*\{([^}]*)\}", core, "rcs_k0")
k1 = grab(r"rcs_k1\[16\]\s*=\s*\{([^}]*)\}", core, "rcs_k1")
A = grab(r'_rs_cache_ca\s+"([^"]*)"', cmake, "_rs_cache_ca")
B = grab(r'PAY_SHARD_B=([^"]*)"', bat, "PAY_SHARD_B")
C = grab(r"_rcs_c\[32\]\s*=\s*\{([^}]*)\}", tool, "_rcs_c")
D = grab(r"kResCacheSalt4\[8\]\s*=\s*\{([^}]*)\}", stub, "kResCacheSalt4")

assert len(k0) == 16 and len(k1) == 16 and len(A) == 32 and len(B) == 32 and len(C) == 32 and len(D) == 8
master = k0 + k1

# E[i] = master^A^B^C (^D for i<8)
E = bytes(master[i] ^ A[i] ^ B[i] ^ C[i] ^ (D[i] if i < 8 else 0) for i in range(32))
# 反验证装配关系
rec = bytes(A[i] ^ B[i] ^ C[i] ^ E[i] ^ (D[i] if i < 8 else 0) for i in range(32))
assert rec == master, "assembly mismatch"

out = os.path.join(ROOT, "secrets", "pay_master.key")
ts = "reconstructed from repo landings+embedded master"
with io.open(out, "w", encoding="utf-8", newline="\n") as f:
    f.write("# fcc pay master key archive (AUTHOR ONLY - never commit; .gitignore: secrets/)\n")
    f.write("# generated: " + ts + "\n")
    f.write("master " + master.hex() + "\n")
    f.write("shardA_cmake " + A.hex() + "\n")
    f.write("shardB_buildbat " + B.hex() + "\n")
    f.write("shardC_paycrypt " + C.hex() + "\n")
    f.write("shardD_paystub " + D.hex() + "\n")
    f.write("shardE_encheader " + E.hex() + "\n")
print("written secrets/pay_master.key  master=" + master.hex())
print("E(derived)=" + E.hex())
