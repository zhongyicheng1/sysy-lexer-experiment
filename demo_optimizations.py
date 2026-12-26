#!/usr/bin/env python3
"""
Lab4 优化效果展示脚本（简洁版）。

和 verify_optimizations.py 的区别：
  - verify_optimizations.py：严格回归，检查较多，失败返回非 0；
  - demo_optimizations.py：用于答辩演示，只打印每项优化的前后对比和耗时。

本脚本仍然会在证据不足时返回非 0，不会伪造"优化成功"。
"""

from __future__ import annotations

import argparse
import os
import shutil
import sys
import tempfile
import time
from pathlib import Path

from verify_optimizations import (
    ROOT,
    block_containing,
    compile_and_run,
    compile_ir,
    count_matches,
    link_ir,
    median_time,
    run_program,
)


class Demo:
    def __init__(self):
        self.failed = False

    def require(self, condition: bool, message: str):
        if not condition:
            self.failed = True
            print(f"  [FAIL] {message}")
        else:
            print(f"  [OK] {message}")


def blocks_with(text: str, needle: str):
    current = None
    result = []
    for line in text.splitlines():
        if line.strip().endswith(":") and "Block" in line:
            current = line.strip().rstrip(":")
        if needle in line and current and current not in result:
            result.append(current)
    return result


def main_ir_only(text: str):
    start = text.find("define i32 @main")
    if start < 0:
        return text
    end = text.find("\n}", start)
    return text[start : end + 2 if end >= 0 else len(text)]


def compile_no_link(src: Path, opt: int, out: Path, env=None):
    res, elapsed = compile_ir(src, out, opt, env=env)
    if res.returncode != 0:
        raise RuntimeError(f"compile failed: {src.name} -O{opt}")
    return res, elapsed


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--no-build", action="store_true")
    args = parser.parse_args()

    if not args.no_build:
        import subprocess

        if subprocess.run(["make", "-j2"], cwd=str(ROOT)).returncode != 0:
            print("build failed")
            return 1

    demo = Demo()
    tmpdir = Path(tempfile.mkdtemp(prefix="lab4_demo_"))

    try:
        # ---------- 基础 SSA：不可达 + DCE + mem2reg ----------
        print("=" * 70)
        print("基础 SSA：不可达删除 / DCE / mem2reg")
        print("=" * 70)

        unreach = ROOT / "testcase" / "optimize" / "eliUnreachablebb" / "instafterret.sy"
        u0 = tmpdir / "unreach_O0.ll"
        u1 = tmpdir / "unreach_O1.ll"
        compile_no_link(unreach, 0, u0)
        compile_no_link(unreach, 1, u1)
        print(f"  不可达删除 instafterret:")
        print(f"    O0 IR大小 = {u0.stat().st_size} 字节")
        print(f"    O1 IR大小 = {u1.stat().st_size} 字节")
        demo.require(u1.stat().st_size < 8000, "O1 IR 大小 < 8000")

        dce_src = ROOT / "testcase" / "optimize" / "basic_mem2reg" / "noloadstore.sy"
        dce0 = tmpdir / "noloadstore_O0.ll"
        dce1 = tmpdir / "noloadstore_O1.ll"
        compile_no_link(dce_src, 0, dce0)
        compile_no_link(dce_src, 1, dce1)
        ir0 = dce0.read_text(errors="replace")
        ir1 = dce1.read_text(errors="replace")
        print("  DCE + mem2reg noloadstore:")
        print(f"    O0 alloca={count_matches(ir0, 'alloca')} "
              f"load={count_matches(ir0, 'load ')} "
              f"store={count_matches(ir0, 'store ')}")
        print(f"    O1 alloca={count_matches(ir1, 'alloca')} "
              f"load={count_matches(ir1, 'load ')} "
              f"store={count_matches(ir1, 'store ')}")
        demo.require(count_matches(ir1, "alloca") == 0, "noloadstore O1 无 alloca")

        phi_src = ROOT / "testcase" / "optimize" / "mem2reg" / "complex_phi.sy"
        p0 = tmpdir / "complex_phi_O0.ll"
        p1 = tmpdir / "complex_phi_O1.ll"
        compile_no_link(phi_src, 0, p0)
        compile_no_link(phi_src, 1, p1)
        pir0 = p0.read_text(errors="replace")
        pir1 = p1.read_text(errors="replace")
        print("  mem2reg complex_phi:")
        print(f"    O0 alloca={count_matches(pir0, 'alloca')} "
              f"phi={count_matches(pir0, ' = phi ')}")
        print(f"    O1 alloca={count_matches(pir1, 'alloca')} "
              f"phi={count_matches(pir1, ' = phi ')}")
        demo.require(count_matches(pir1, "alloca") == 0 and
                     count_matches(pir1, " = phi ") > 0,
                     "complex_phi O1 无 alloca 且有 phi")

        # ---------- TCO ----------
        print("=" * 70)
        print("TCO：尾递归转循环")
        print("=" * 70)
        tco_src = ROOT / "testcase" / "optimize" / "demo" / "tco_demo.sy"
        t0, _, r0 = compile_and_run(tco_src, 0, None, tmpdir)
        t1, _, r1 = compile_and_run(tco_src, 1, None, tmpdir)
        t0ir = t0.read_text(errors="replace")
        t1ir = t1.read_text(errors="replace")
        print(f"  输出：O0={r0.stdout.strip()}  O1={r1.stdout.strip()}")
        print(f"  call @fact：O0={count_matches(t0ir, 'call i32 @fact')} "
              f"O1={count_matches(t1ir, 'call i32 @fact')}")
        demo.require(r0.stdout.strip() == "120" and r1.stdout.strip() == "120",
                     "TCO 前后输出一致")
        demo.require(count_matches(t1ir, "call i32 @fact") == 0 or
                     count_matches(t1ir, "call i32 @fact") <
                     count_matches(t0ir, "call i32 @fact"),
                     "TCO 后递归调用数量减少")

        # ---------- FRE ----------
        print("=" * 70)
        print("FRE BasicBlock：表达式 + 内存 + 纯函数调用")
        print("=" * 70)
        fre_src = ROOT / "testcase" / "optimize" / "demo" / "fre_pure_call.sy"
        f0, _, fr0 = compile_and_run(fre_src, 0, "5\n", tmpdir)
        f1, _, fr1 = compile_and_run(fre_src, 1, "5\n", tmpdir)
        f0ir = f0.read_text(errors="replace")
        f1ir = f1.read_text(errors="replace")
        print(f"  输出：O0={fr0.stdout.strip()}  O1={fr1.stdout.strip()}")
        print(f"  call @add1：O0={count_matches(f0ir, 'call i32 @add1')} "
              f"O1={count_matches(f1ir, 'call i32 @add1')}")
        print(f"  add 指令数：O0={count_matches(f0ir, 'add i32')} "
              f"O1={count_matches(f1ir, 'add i32')}")
        demo.require(fr0.stdout.strip() == "24" and fr1.stdout.strip() == "24",
                     "FRE 前后输出一致")
        demo.require(count_matches(f1ir, "call i32 @add1") == 1,
                     "两个纯函数 add1 调用合并成一个")
        demo.require(count_matches(f1ir, "add i32") <
                     count_matches(f0ir, "add i32"),
                     "重复表达式减少")

        # FRE impure call 不合并
        imp_src = ROOT / "testcase" / "optimize" / "demo" / "fre_impure_call.sy"
        imp, _, imp_run = compile_and_run(imp_src, 1, "3\n4\n", tmpdir)
        impir = imp.read_text(errors="replace")
        print(f"  impure getint 调用数：{count_matches(impir, 'call i32 @getint')}，"
              f"输出={imp_run.stdout.strip()}")
        demo.require(count_matches(impir, "call i32 @getint") == 2,
                     "impure getint 调用没有被错误合并")

        # ---------- GVN/GCM ----------
        print("=" * 70)
        print("GVN/GCM：跨基本块标量值编号与代码移动")
        print("=" * 70)
        g_src = ROOT / "testcase" / "optimize" / "demo" / "gvn_demo.sy"
        g0, _, _ = compile_and_run(g_src, 0, "5\n", tmpdir)
        g1, g1_exe, _ = compile_and_run(g_src, 1, "5\n", tmpdir)
        g0ir = g0.read_text(errors="replace")
        g1ir = g1.read_text(errors="replace")
        print(f"  mul 数量：O0={count_matches(g0ir, ' mul ')} "
              f"O1={count_matches(g1ir, ' mul ')}")
        print(f"  mul 所在块：O0={blocks_with(g0ir, ' mul ')} O1={blocks_with(g1ir, ' mul ')}")
        for text, expected in [("5\n", "17"), ("-1\n", "112")]:
            run, _ = run_program(g1_exe, text)
            demo.require(run.returncode == 0 and run.stdout.strip() == expected,
                         f"GVN O1 输入 {text.strip()} 输出 {expected}")
        demo.require(count_matches(g0ir, " mul ") == 2 and
                     count_matches(g1ir, " mul ") == 1,
                     "重复 mul 从 2 条减少为 1 条")

        # ---------- LICM ----------
        print("=" * 70)
        print("LICM：循环不变量外提")
        print("=" * 70)
        l_src = ROOT / "testcase" / "optimize" / "demo" / "licm_demo.sy"
        l0, _, lr0 = compile_and_run(l_src, 0, "5\n2\n3\n", tmpdir)
        l1, _, lr1 = compile_and_run(l_src, 1, "5\n2\n3\n", tmpdir)
        l0ir = l0.read_text(errors="replace")
        l1ir = l1.read_text(errors="replace")
        print(f"  输出：O0={lr0.stdout.strip()}  O1={lr1.stdout.strip()}")
        print(f"  mul 所在块：O0={blocks_with(l0ir, ' mul ')} O1={blocks_with(l1ir, ' mul ')}")
        demo.require(lr0.stdout.strip() == "45" and lr1.stdout.strip() == "45",
                     "LICM 前后输出一致")
        demo.require(block_containing(l1ir, "mul i32") == "Block0",
                     "O1 的 mul 被移到 Block0/preheader")
        demo.require(block_containing(l0ir, "mul i32") != "Block0",
                     "O0 的 mul 仍在循环体内")

        # ---------- 编译时间和运行时间 ----------
        print("=" * 70)
        print("优化时间对比：没有优化(-O0) vs 有优化(-O1)")
        print("=" * 70)

        noload_src = ROOT / "testcase" / "optimize" / "basic_mem2reg" / "noloadstore.sy"
        compile_times = {}
        for opt in [0, 1]:
            out = tmpdir / f"noload_timing_O{opt}.ll"

            def compile_once(o=opt, target=out):
                started = time.perf_counter()
                res = compile_ir(noload_src, target, o)[0]
                if res.returncode != 0:
                    raise RuntimeError("noloadstore compile failed")
                return time.perf_counter() - started

            compile_times[opt], _ = median_time(compile_once, args.repeats)

        print("  编译时间 noloadstore.sy:")
        print(f"    -O0: {compile_times[0]:.3f} s")
        print(f"    -O1: {compile_times[1]:.3f} s")
        print(f"    优化编译开销: {compile_times[1] - compile_times[0]:+.3f} s")

        bench_src = ROOT / "testcase" / "optimize" / "scalar_licm" / "licm1.sy"
        bench_in = (ROOT / "testcase" / "optimize" / "scalar_licm" / "licm1.in").read_text()
        run_times = {}
        for opt in [0, 1]:
            ll = tmpdir / f"licm_bench_O{opt}.ll"
            exe = tmpdir / f"licm_bench_O{opt}.bin"
            compile_no_link(bench_src, opt, ll)
            link = link_ir(ll, exe)
            if link.returncode != 0:
                raise RuntimeError("licm1 link failed")

            check, _ = run_program(exe, bench_in)
            if check.returncode != 0 or check.stdout.strip() != "-278511294":
                raise RuntimeError("licm1 output mismatch")

            def run_once(e=exe):
                started = time.perf_counter()
                r, _ = run_program(e, bench_in)
                if r.returncode != 0 or r.stdout.strip() != "-278511294":
                    raise RuntimeError("licm1 runtime output mismatch")
                return time.perf_counter() - started

            run_times[opt], _ = median_time(run_once, args.repeats)

        print("  运行时间 licm1.sy (n=5000000):")
        print(f"    -O0: {run_times[0]:.4f} s")
        print(f"    -O1: {run_times[1]:.4f} s")
        if run_times[1] > 0:
            print(f"    -O1 / -O0 = {run_times[1] / run_times[0]:.2f}")
            print(f"    节省运行时间比例 = {(1 - run_times[1] / run_times[0]) * 100:.1f}%")
            print(f"    加速比 = {run_times[0] / run_times[1]:.2f}x")

        # 同一个 O1 流水线，只关闭 LICM，测 LICM 单项的收益。
        licm_off_ll = tmpdir / "licm_bench_O1_no_licm.ll"
        licm_off_exe = tmpdir / "licm_bench_O1_no_licm.bin"
        env_no_licm = os.environ.copy()
        env_no_licm["LAB4_SKIP_LICM"] = "1"
        compile_no_link(bench_src, 1, licm_off_ll, env=env_no_licm)
        link = link_ir(licm_off_ll, licm_off_exe)
        if link.returncode != 0:
            raise RuntimeError("licm1 no-LICM link failed")
        check, _ = run_program(licm_off_exe, bench_in)
        if check.returncode != 0 or check.stdout.strip() != "-278511294":
            raise RuntimeError("licm1 no-LICM output mismatch")

        def run_no_licm_once():
            started = time.perf_counter()
            r, _ = run_program(licm_off_exe, bench_in)
            if r.returncode != 0 or r.stdout.strip() != "-278511294":
                raise RuntimeError("licm1 no-LICM runtime output mismatch")
            return time.perf_counter() - started

        licm_off_time, _ = median_time(run_no_licm_once, args.repeats)
        print("  LICM 单项对比（同为 -O1，只跳过 LICM）：")
        print(f"    开启 LICM: {run_times[1]:.4f} s")
        print(f"    关闭 LICM: {licm_off_time:.4f} s")
        print(f"    LICM 节省: {licm_off_time - run_times[1]:+.4f} s")

        demo.require(run_times[1] < run_times[0],
                     "LICM benchmark: -O1 is faster than -O0")
        demo.require(run_times[1] < licm_off_time,
                     "LICM pass itself reduces the benchmark runtime")
        demo.require(compile_times[1] < 10.0,
                     "noloadstore -O1 编译仍低于 optimize_test 的 10 秒限制")

        print("  说明：TCO/FRE/GVN 的小测例运行时间太短，")
        print("        其运行时间差异在测量噪声内；它们的效果用上面的 IR 指标证明。")

        # O1/O2 说明
        print("=" * 70)
        print("O1 和 O2 的区别")
        print("=" * 70)
        print("  当前 main.cpp 只判断 optimizeLevel > 0；")
        print("  O1 和 O2 执行的是同一套优化流水线。")
        print("  本项目的 -O2 没有额外的优化 Pass，因此 O1/O2 的 IR 相同，")
        print("  时间差异只是测量噪声。")

    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)

    print("=" * 70)
    if demo.failed:
        print("DEMO FAILED")
        return 1
    print("DEMO PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
