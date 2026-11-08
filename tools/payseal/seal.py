# tools/payseal/seal.py — 运营期密封流水线（风主令：全程只用仓库内材料）
# 步骤：derive master key(仓库落点重建) -> strip comments(明文主档同步) ->
#       encrypt x10(含交叉校验: 落点必须还原主档) -> verify x10 -> decrypt roundtrip 逐字节
import os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(ROOT, "build_pay_tests", "paycrypt.exe")
SECRETS = os.path.join(ROOT, "secrets")
PLAIN = os.path.join(SECRETS, "plaintext")
ENCDIR = os.path.join(ROOT, "src", "pay")
STUB = os.path.join(ENCDIR, "pay_stub.h")
RTDIR = os.path.join(ROOT, "build_pay_tests", "seal_roundtrip")

# 密封清单 10 = 原 9 + pay_site.cpp（含服务端共享密钥，#11630；genint hash 布局保持 8）
SET10 = ["pay_core.cpp", "pay_crypto.cpp", "pay_channel.cpp", "pay_core.h",
         "pay_crypto.h", "pay_state_fmt.h", "pay_ui.cpp", "pay_ui.h",
         "pay_creds_master.cpp", "pay_site.cpp"]


def run(cmd):
    print("$ " + " ".join(cmd))
    r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if r.stdout.strip():
        print("  " + r.stdout.strip().replace("\n", "\n  "))
    if r.stderr.strip():
        print("  ! " + r.stderr.strip().replace("\n", "\n  "), file=sys.stderr)
    return r


def landings():
    import io, re

    def rd(p):
        return io.open(os.path.join(ROOT, p), encoding="utf-8", errors="replace").read()
    a = re.search(r'_rs_cache_ca\s+"([^"]*)"', rd("CMakeLists.txt")).group(1)
    b = re.search(r'PAY_SHARD_B=([^"\n]*)', rd("build.bat")).group(1).strip().rstrip('"')
    return a, b


def main():
    assert os.path.exists(TOOL), "missing host tool: " + TOOL
    # 0) 主档重建（仓库内材料推导，幂等）
    r = run([sys.executable, os.path.join(HERE, "derive_master_key.py")])
    assert r.returncode == 0, "derive failed"
    # 1) 明文主档同步（剥注释+字面量拆分，语义安全）
    r = run([sys.executable, os.path.join(HERE, "strip_comments.py")])
    assert r.returncode == 0, "strip failed"
    a, b = landings()
    fails = []
    os.makedirs(RTDIR, exist_ok=True)
    # 2) encrypt x10（-a/-b/--stub 交叉校验：落点必须还原主档 → 全链自洽铁证）
    for n in SET10:
        r = run([TOOL, "encrypt", "--in", os.path.join(PLAIN, n),
                 "--out", os.path.join(ENCDIR, n + ".enc"),
                 "--secrets", SECRETS, "-a", a, "-b", b, "--stub", STUB])
        if r.returncode != 0:
            fails.append("encrypt " + n)
    # 3) verify x10
    for n in SET10:
        r = run([TOOL, "verify", "--in", os.path.join(ENCDIR, n + ".enc"),
                 "-a", a, "-b", b, "--stub", STUB])
        if r.returncode != 0:
            fails.append("verify " + n)
    # 4) roundtrip 逐字节（decrypt 落点装配路径 → 与主档比对）
    kind = lambda n: ("core" if n == "pay_core.cpp" else
                      "crypto" if n == "pay_crypto.cpp" else
                      "creds" if n == "pay_creds_master.cpp" else "hdr")
    for n in SET10:
        outp = os.path.join(RTDIR, n)
        r = run([TOOL, "decrypt", "--in", os.path.join(ENCDIR, n + ".enc"),
                 "--out", outp, "--kind", kind(n), "-a", a, "-b", b, "--stub", STUB])
        if r.returncode != 0:
            fails.append("decrypt " + n)
            continue
        with open(os.path.join(PLAIN, n), "rb") as f1, open(outp, "rb") as f2:
            if f1.read() != f2.read():
                fails.append("roundtrip-bytes " + n)
    print("=" * 53)
    if fails:
        print("SEAL FAIL:", *fails, sep="\n  - ")
        sys.exit(1)
    print("SEAL OK: encrypt x10 + verify x10 + roundtrip x10 (byte-identical)")


if __name__ == "__main__":
    main()
