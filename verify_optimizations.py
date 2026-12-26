#!/usr/bin/env python3
"""
Lab4 优化验收脚本。

目标：
  1. 基础功能/自动测试真正通过（不能把 Compile Error 当成 Passed）；
  2. 每项优化都有 IR 证据，而不是只比较程序输出；
  3. FRE 的 Memory+Call 功能有独立测试；
  4. 输出有优化/无优化的编译时间和运行时间；
  5. 每次失败返回非 0。

使用：
  python3 verify_optimizations.py --clean
  python3 verify_optimizations.py --quick
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent
COMPILER = ROOT / "bin" / "compiler"
CLANG = "clang-15"


def strip_ansi(text: str) -> str:
    return re.sub(r"\x1b\[[0-9;]*m", "", text)


def run_cmd(cmd, *, cwd=ROOT, input_text=None, timeout=60, env=None):
    return subprocess.run(
        cmd,
        cwd=str(cwd),
        input=input_text,
        text=True,
        capture_output=True,
        timeout=timeout,
        env=env,
    )


class Checker:
    def __init__(self):
        self.failures = []
        self.passes = 0

    def check(self, condition: bool, message: str):
        if condition:
            self.passes += 1
            print(f"[PASS] {message}")
        else:
            self.failures.append(message)
            print(f"[FAIL] {message}")

    def require(self, condition: bool, message: str):
        self.check(condition, message)
        if not condition:
            raise RuntimeError(message)


def compile_ir(src: Path, out_ll: Path, opt: int, timeout=60, env=None):
    started = time.perf_counter()
    res = run_cmd(
        [str(COMPILER), "-llvm", "-o", str(out_ll), f"-O{opt}", str(src)],
        timeout=timeout,
        env=env,
    )
    return res, time.perf_counter() - started


def link_ir(ll: Path, out_bin: Path, timeout=60):
    return run_cmd(
        [
            CLANG,
            str(ll),
            "-static",
            f"-L{ROOT / 'lib'}",
            "-lsysy_x86",
            "-o",
            str(out_bin),
            "-w",
        ],
        timeout=timeout,
    )


def run_program(exe: Path, input_text: str | None = None, timeout=10):
    started = time.perf_counter()
    res = run_cmd([str(exe)], input_text=input_text, timeout=timeout)
    return res, time.perf_counter() - started


def compile_and_run(src: Path, opt: int, input_text: str | None, tmpdir: Path):
    name = src.stem
    ll = tmpdir / f"{name}_O{opt}.ll"
    exe = tmpdir / f"{name}_O{opt}.bin"

    comp, _ = compile_ir(src, ll, opt)
    if comp.returncode != 0:
        raise RuntimeError(f"compile failed: {src} -O{opt}: {comp.stderr[-500:]}")

    link = link_ir(ll, exe)
    if link.returncode != 0:
        raise RuntimeError(f"link failed: {src} -O{opt}: {link.stderr[-500:]}")

    run, _ = run_program(exe, input_text)
    if run.returncode == 124:
        raise RuntimeError(f"timeout: {src} -O{opt}")
    if run.returncode == 139:
        raise RuntimeError(f"runtime error: {src} -O{opt}")
    return ll, exe, run


def count_matches(text: str, needle: str) -> int:
    return text.count(needle)


def main_ir(text: str) -> str:
    start = text.find("define i32 @main")
    if start < 0:
        return text
    end = text.find("\n}", start)
    return text[start : end + 2 if end >= 0 else len(text)]


def block_containing(text: str, needle: str) -> str | None:
    """返回 main 中第一条包含 needle 的指令所在 block 标签。"""
    current = None
    for line in main_ir(text).splitlines():
        m = re.match(r"^([A-Za-z_][A-Za-z0-9_]*):$", line.strip())
        if m:
            current = m.group(1)
        elif needle in line:
            return current
    return None


def check_output(checker: Checker, label: str, run, expected_stdout: str, expected_rc=0):
    checker.check(
        run.returncode == expected_rc,
        f"{label} exit code {run.returncode} (expected {expected_rc})",
    )
    checker.check(
        run.stdout.strip() == expected_stdout.strip(),
        f"{label} stdout {run.stdout.strip()!r} (expected {expected_stdout.strip()!r})",
    )


def clean_stale_optimize_outputs():
    outdir = ROOT / "test_output"
    outdir.mkdir(exist_ok=True)
    for name in [
        "noloadstore.ll",
        "samebb.ll",
        "complex_phi.ll",
        "blockafterret.ll",
        "instafterret.ll",
    ]:
        path = outdir / name
        if path.exists():
            path.unlink()


def check_official_optimize_test(checker: Checker):
    clean_stale_optimize_outputs()
    res = run_cmd(["python3", "optimize_test.py"], timeout=90)
    text = strip_ansi(res.stdout + res.stderr)
    print("----- optimize_test.py -----")
    print(text)

    for bad in [
        "Compile Error on",
        "OutPut Error on",
        "Link Error on",
        "Wrong Answer on",
        "Time Limit Execced on",
        "RunTime Error on",
    ]:
        checker.check(bad not in text, f"optimize_test does not contain {bad!r}")

    required = [
        "Correct Answer on testcase/optimize/basic_mem2reg/noloadstore.sy",
        "Optimize Test Passed on noloadstore.sy",
        "Correct Answer on testcase/optimize/basic_mem2reg/samebb.sy",
        "Optimize Test Passed on samebb.sy",
        "Correct Answer on testcase/optimize/mem2reg/complex_phi.sy",
        "Correct Answer on testcase/optimize/eliUnreachablebb/blockafterret.sy",
        "Correct Answer on testcase/optimize/eliUnreachablebb/instafterret.sy",
        "Optimize Test Passed on blockafterret.sy",
        "Optimize Test Passed on instafterret.sy",
    ]
    for line in required:
        checker.check(line in text, f"optimize_test contains: {line}")

    # 真正检查 noloadstore 的 IR，而不是依赖脚本的旧文件假通过。
    noloadstore_ll = ROOT / "test_output" / "noloadstore.ll"
    checker.require(noloadstore_ll.exists(), "test_output/noloadstore.ll exists")
    noloadstore_ir = noloadstore_ll.read_text(errors="replace")
    checker.check("alloca" not in noloadstore_ir, "noloadstore IR has no alloca")

    complex_ll = ROOT / "test_output" / "complex_phi.ll"
    checker.require(complex_ll.exists(), "test_output/complex_phi.ll exists")
    complex_ir = complex_ll.read_text(errors="replace")
    checker.check("alloca" not in complex_ir, "complex_phi IR has no alloca")
    checker.check(" = phi " in complex_ir, "complex_phi IR contains phi")

    for name in ["blockafterret.ll", "instafterret.ll"]:
        p = ROOT / "test_output" / name
        checker.require(p.exists(), f"test_output/{name} exists")
        checker.check(p.stat().st_size < 8000, f"{name} size < 8000 bytes")


def check_demo_tests(checker: Checker, tmpdir: Path):
    demo_dir = ROOT / "testcase" / "optimize" / "demo"

    # ---------- TCO ----------
    tco_src = demo_dir / "tco_demo.sy"
    tco_o0_ll, _, tco_o0_run = compile_and_run(tco_src, 0, None, tmpdir)
    tco_o1_ll, _, tco_o1_run = compile_and_run(tco_src, 1, None, tmpdir)
    check_output(checker, "TCO O0", tco_o0_run, "120")
    check_output(checker, "TCO O1", tco_o1_run, "120")
    tco_o0 = tco_o0_ll.read_text(errors="replace")
    tco_o1 = tco_o1_ll.read_text(errors="replace")
    checker.check(
        count_matches(tco_o0, "call i32 @fact") > count_matches(tco_o1, "call i32 @fact"),
        "TCO removes a self-recursive call @fact",
    )
    checker.check(
        count_matches(tco_o1, "call i32 @fact") == 1,
        "TCO O1 still has the main -> fact call",
    )

    # ---------- FRE 纯函数调用 CSE ----------
    fre_src = demo_dir / "fre_pure_call.sy"
    fre_o0_ll, _, fre_o0_run = compile_and_run(fre_src, 0, "5\n", tmpdir)
    fre_o1_ll, _, fre_o1_run = compile_and_run(fre_src, 1, "5\n", tmpdir)
    check_output(checker, "FRE pure-call O0", fre_o0_run, "24")
    check_output(checker, "FRE pure-call O1", fre_o1_run, "24")
    fre_o0 = fre_o0_ll.read_text(errors="replace")
    fre_o1 = fre_o1_ll.read_text(errors="replace")
    checker.check(
        count_matches(fre_o0, "call i32 @add1") == 2,
        "FRE test O0 has two add1 calls",
    )
    checker.check(
        count_matches(fre_o1, "call i32 @add1") == 1,
        "FRE pure-call CSE merges two add1 calls into one",
    )
    checker.check(
        count_matches(fre_o1, "add i32") < count_matches(fre_o0, "add i32"),
        "FRE/SSA reduces the number of add instructions",
    )

    # ---------- FRE impure call ----------
    impure_src = demo_dir / "fre_impure_call.sy"
    impure_o1_ll, _, impure_o1_run = compile_and_run(impure_src, 1, "3\n4\n", tmpdir)
    check_output(checker, "FRE impure-call", impure_o1_run, "7")
    impure_ir = impure_o1_ll.read_text(errors="replace")
    checker.check(
        count_matches(impure_ir, "call i32 @getint") == 2,
        "FRE does not CSE impure getint calls",
    )

    # ---------- FRE pure call reads global, store invalidates ----------
    global_src = demo_dir / "fre_global_call.sy"
    global_o1_ll, _, global_o1_run = compile_and_run(global_src, 1, None, tmpdir)
    check_output(checker, "FRE global-store call", global_o1_run, "3")
    global_ir = global_o1_ll.read_text(errors="replace")
    checker.check(
        count_matches(global_ir, "call i32 @readg") == 2,
        "FRE does not CSE pure calls across a global store",
    )

    # ---------- GVN/GCM ----------
    gvn_src = demo_dir / "gvn_demo.sy"
    gvn_o0_ll, _, _ = compile_and_run(gvn_src, 0, "5\n", tmpdir)
    gvn_o1_ll, gvn_o1_exe, _ = compile_and_run(gvn_src, 1, "5\n", tmpdir)
    gvn_o0 = gvn_o0_ll.read_text(errors="replace")
    gvn_o1 = gvn_o1_ll.read_text(errors="replace")
    checker.check(
        count_matches(gvn_o0, " mul ") == 2 and count_matches(gvn_o1, " mul ") == 1,
        "GVN/GCM reduces mul instructions from 2 to 1",
    )
    for text, expected in [("5\n", "17"), ("-1\n", "112")]:
        run, _ = run_program(gvn_o1_exe, text)
        checker.check(
            run.returncode == 0 and run.stdout.strip() == expected,
            f"GVN O1 input {text.strip()} -> {expected}",
        )

    # ---------- LICM ----------
    licm_src = demo_dir / "licm_demo.sy"
    licm_o0_ll, _, licm_o0_run = compile_and_run(licm_src, 0, "5\n2\n3\n", tmpdir)
    licm_o1_ll, _, licm_o1_run = compile_and_run(licm_src, 1, "5\n2\n3\n", tmpdir)
    check_output(checker, "LICM O0", licm_o0_run, "45")
    check_output(checker, "LICM O1", licm_o1_run, "45")
    licm_o0 = licm_o0_ll.read_text(errors="replace")
    licm_o1 = licm_o1_ll.read_text(errors="replace")
    checker.check(
        block_containing(licm_o1, "mul i32") == "Block0",
        "LICM O1 hoists the loop-invariant multiply to Block0/preheader",
    )
    checker.check(
        block_containing(licm_o0, "mul i32") != "Block0",
        "LICM O0 multiply is still in the loop body",
    )

    # ---------- ADCE correctness (not selected as bonus item) ----------
    adce_src = ROOT / "testcase" / "optimize" / "adce" / "adce1.sy"
    adce_o1_ll, adce_o1_exe, adce_o1_run = compile_and_run(adce_src, 1, "1000000000\n", tmpdir)
    check_output(checker, "ADCE adce1 O1", adce_o1_run, "45")


def check_full_regression(checker: Checker):
    for group in ["Basic", "Advanced"]:
        for opt in [1, 2]:
            res = run_cmd(
                ["python3", "test.py", "--stage", "llvm", "--group", group, "--opt", str(opt)],
                timeout=180,
            )
            text = strip_ansi(res.stdout + res.stderr)
            ok = "Passed: 100 / 100" in text and res.returncode == 0
            checker.check(ok, f"{group} -O{opt} passes 100/100")

    # tensor O1
    src = ROOT / "testcase" / "tensor" / "111_tensor_comprehensive.sy"
    expected = (ROOT / "testcase" / "tensor" / "111_tensor_comprehensive.out").read_text(
        errors="replace"
    )
    tmpdir = Path(tempfile.mkdtemp(prefix="lab4_tensor_"))
    try:
        ll, exe, run = compile_and_run(src, 1, None, tmpdir)
        actual = run.stdout
        if actual and not actual.endswith("\n"):
            actual += "\n"
        actual += f"{run.returncode}\n"
        norm = lambda s: "\n".join(line.rstrip() for line in s.replace("\r\n", "\n").splitlines())
        checker.check(
            norm(actual) == norm(expected),
            "tensor comprehensive -O1 matches expected output and exit code",
        )
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)


def median_time(fn, repeats: int):
    values = []
    for _ in range(repeats):
        value = fn()
        values.append(value)
    return statistics.median(values), values


def check_timing(checker: Checker, tmpdir: Path, repeats: int):
    """
    对比 -O0/-O1/-O2 的：
      * 编译器编译耗时
      * 生成程序运行耗时
    本项目 O1/O2 使用同一优化流水线，输出会说明这一点。
    """
    # 大函数：观察编译时间（优化开销）
    noload_src = ROOT / "testcase" / "optimize" / "basic_mem2reg" / "noloadstore.sy"
    compile_times = {}
    for opt in [0, 1, 2]:
        ll = tmpdir / f"noloadstore_O{opt}.ll"

        def compile_once(o=opt, out=ll):
            started = time.perf_counter()
            res = run_cmd(
                [str(COMPILER), "-llvm", "-o", str(out), f"-O{o}", str(noload_src)],
                timeout=30,
            )
            if res.returncode != 0:
                raise RuntimeError(f"noloadstore compile -O{o} failed")
            return time.perf_counter() - started

        compile_times[opt], _ = median_time(compile_once, repeats)

    print("\n----- compile time: noloadstore.sy -----")
    for opt in [0, 1, 2]:
        print(f"  -O{opt}: {compile_times[opt]:.3f} s (median of {repeats})")

    # LICM 大输入：观察运行时间（优化收益）
    licm_src = ROOT / "testcase" / "optimize" / "scalar_licm" / "licm1.sy"
    licm_input = (ROOT / "testcase" / "optimize" / "scalar_licm" / "licm1.in").read_text()
    run_times = {}
    compile_for_run = {}
    for opt in [0, 1, 2]:
        ll = tmpdir / f"licm1_O{opt}.ll"
        exe = tmpdir / f"licm1_O{opt}.bin"
        res = run_cmd(
            [str(COMPILER), "-llvm", "-o", str(ll), f"-O{opt}", str(licm_src)],
            timeout=30,
        )
        if res.returncode != 0:
            raise RuntimeError(f"licm1 compile -O{opt} failed")
        link = link_ir(ll, exe)
        if link.returncode != 0:
            raise RuntimeError(f"licm1 link -O{opt} failed")

        run_check, _ = run_program(exe, licm_input)
        checker.check(
            run_check.returncode == 0 and run_check.stdout.strip() == "-278511294",
            f"licm1 -O{opt} output correct",
        )

        def run_once(e=exe):
            started = time.perf_counter()
            res, _ = run_program(e, licm_input)
            if res.returncode != 0 or res.stdout.strip() != "-278511294":
                raise RuntimeError("licm1 runtime output mismatch")
            return time.perf_counter() - started

        run_times[opt], _ = median_time(run_once, repeats)

    print("\n----- runtime: licm1.sy (n=5000000) -----")
    for opt in [0, 1, 2]:
        print(f"  -O{opt}: {run_times[opt]:.4f} s (median of {repeats})")

    best_opt = min(run_times, key=run_times.get)
    print(f"  fastest measured: -O{best_opt}")
    print("  note: this compiler uses the same -O1/-O2 optimization pipeline;")
    print("        this is a benchmark/time comparison, not a compiler AutoTuner.")

    # 时间选优必须至少说明：O1 不慢于 O0 时才算优化收益演示成立。
    checker.check(
        run_times[1] <= run_times[0] * 1.25,
        "LICM benchmark: -O1 runtime is not worse than -O0 (measurement noise tolerated)",
    )
    checker.check(
        compile_times[1] < 10.0,
        "noloadstore -O1 compile time stays below optimize_test timeout",
    )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--clean", action="store_true", help="make clean before make")
    parser.add_argument("--no-build", action="store_true", help="skip make")
    parser.add_argument("--quick", action="store_true", help="skip Basic/Advanced full regression")
    parser.add_argument("--repeats", type=int, default=3, help="timing repetitions")
    args = parser.parse_args()

    checker = Checker()

    if not args.no_build:
        if args.clean:
            res = subprocess.run(["make", "clean"], cwd=str(ROOT))
            if res.returncode != 0:
                print("make clean failed")
                return 1
        res = subprocess.run(["make", "-j2"], cwd=str(ROOT))
        if res.returncode != 0:
            print("build failed")
            return 1

    checker.require(COMPILER.exists(), "bin/compiler exists")
    checker.require(shutil.which(CLANG), f"{CLANG} exists")

    check_official_optimize_test(checker)

    tmpdir = Path(tempfile.mkdtemp(prefix="lab4_verify_"))
    try:
        check_demo_tests(checker, tmpdir)
        if not args.quick:
            check_full_regression(checker)
        check_timing(checker, tmpdir, max(1, args.repeats))
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)

    print("\n================ SUMMARY ================")
    print(f"passed checks: {checker.passes}")
    print(f"failed checks: {len(checker.failures)}")
    for failure in checker.failures:
        print(f"  - {failure}")
    print("=========================================")

    return 0 if not checker.failures else 1


if __name__ == "__main__":
    sys.exit(main())
