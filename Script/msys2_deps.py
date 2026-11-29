#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""收集 MSYS2 编译产物所需的非系统 DLL —— `msys2Pack` 的 Python 等价物。

为什么要有这个文件
------------------
`msys2Pack` 是本机工具（`D:/Program/Bin/msys2Pack.exe`），CI 上没有它。
但打包这件事不能"本地一套、CI 另一套"，否则"本机出的包能跑、CI 出的包缺
DLL"这种问题只会在用户机器上暴露。所以收集逻辑写成脚本，`PackBuild.py`
找不到 `msys2Pack` 时退回这里（本地优先用 `msys2Pack`，CI 用这个）。

语义与 `msys2Pack` 保持一致（见其 --help）：
  1. 用 `ntldd -R` 解析 exe 的 DLL 依赖，并递归解析二级依赖；
  2. `C:\\Windows` 下的系统 DLL 自动跳过，不复制；
  3. 只复制位于 `-t` 指定目录下的 DLL 到 exe 所在目录，同名覆盖；
  4. `-r` 额外扫描 exe 目录（含子目录）里已有的 DLL 的依赖
     ——`windeployqt` 投放的插件（`platforms/qwindows.dll` 等）靠这一步补全。

用法：
    python Script/msys2_deps.py -e build-pack-release/bin/relayer.exe \\
                               -t C:/msys64/clang64/bin [-r]
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

# ntldd 的输出形如：
#     libc++.dll => C:\msys64\clang64\bin\libc++.dll (0x00007ffb1a2b0000)
#     KERNEL32.dll => C:\Windows\System32\KERNEL32.dll (0x00007ffb2c3d0000)
#     api-ms-win-crt-xxx.dll => not found
_DEP_LINE = re.compile(r"^\s*(\S+)\s+=>\s+(.+?)\s+\(0x[0-9a-fA-F]+\)\s*$")


def _norm(p: Path) -> str:
    """路径比较用的小写规范形式（Windows 大小写不敏感）。"""
    return os.path.normcase(os.path.normpath(str(p)))


def _is_under(child: Path, parent: Path) -> bool:
    c, p = _norm(child), _norm(parent)
    return c == p or c.startswith(p + os.sep)


def _subprocess_env(toolchain_bin: Path) -> dict:
    """ntldd 自己也是 MSYS2 程序，先把工具链 bin 前置进 PATH 才不会缺 DLL。"""
    env = dict(os.environ)
    cur = env.get("PATH", "")
    if _norm(toolchain_bin) not in {_norm(Path(x)) for x in cur.split(os.pathsep) if x}:
        env["PATH"] = str(toolchain_bin) + os.pathsep + cur
    return env


def _resolve_ntldd(toolchain_bin: Path) -> str | None:
    for name in ("ntldd.exe", "ntldd"):
        cand = toolchain_bin / name
        if cand.is_file():
            return str(cand)
    return shutil.which("ntldd") or shutil.which("ntldd.exe")


def _deps_of(target: Path, ntldd: str, env: dict) -> tuple[list[Path], int]:
    """ntldd -R 给出的全部依赖（含递归），已解析成真实路径。

    第二个返回值是"ntldd 解析不出来"的条目数：绝大多数是 API set 契约名
    （`api-ms-win-*` / `ext-ms-*`）和 Windows 内部组件，由加载器在系统里
    解析，本来就不是可分发文件。逐条打 WARN 只会让人以为漏了东西，所以
    只汇总成一行。
    """
    try:
        proc = subprocess.run(
            [ntldd, "-R", str(target)],
            capture_output=True, text=True, errors="replace", env=env,
        )
    except OSError as exc:
        print(f"[WARN] 无法执行 ntldd（{exc}）；{target.name} 的依赖未能解析")
        return [], 0
    if proc.returncode != 0:
        print(f"[WARN] ntldd 解析 {target.name} 失败（exit {proc.returncode}）：{proc.stderr.strip()}")
        return [], 0

    found: list[Path] = []
    unresolved = 0
    for line in proc.stdout.splitlines():
        if "=> not found" in line.lower():
            unresolved += 1
            continue
        m = _DEP_LINE.match(line)
        if not m:
            continue
        found.append(Path(m.group(2).strip()))
    return found, unresolved


def collect(exe: Path, toolchain_bin: Path, recursive: bool = False) -> list[Path]:
    """把工具链目录下的依赖复制到 exe 所在目录，返回实际复制的文件。

    recursive=True 时额外把 exe 目录（含子目录）里已有的 DLL 也交给 ntldd，
    这样 windeployqt 投放的插件目录也能补全依赖。
    """
    exe = exe.resolve()
    toolchain_bin = toolchain_bin.resolve()
    dest_dir = exe.parent
    if not exe.is_file():
        raise FileNotFoundError(f"exe 不存在: {exe}")

    ntldd = _resolve_ntldd(toolchain_bin)
    if ntldd is None:
        raise RuntimeError(
            "找不到 ntldd：pacman -S mingw-w64-clang-x86_64-ntldd"
            "（ucrt64 环境是 mingw-w64-ucrt-x86_64-ntldd）"
        )
    env = _subprocess_env(toolchain_bin)

    targets: list[Path] = [exe]
    if recursive:
        targets += [p for p in sorted(dest_dir.rglob("*.dll")) if p.is_file()]

    copied: dict[str, Path] = {}
    unresolved = 0
    for target in targets:
        deps, missing = _deps_of(target, ntldd, env)
        unresolved += missing
        for dep in deps:
            if not dep.is_file() or not _is_under(dep, toolchain_bin):
                continue          # 系统 DLL、别处的私有 DLL 都不动
            if _is_under(dep, dest_dir):
                continue          # 已经在目标目录里了
            dst = dest_dir / dep.name
            shutil.copy2(dep, dst)
            copied.setdefault(dep.name.lower(), dst)
    if unresolved:
        print(f"    （另有 {unresolved} 个 API set / 系统依赖 ntldd 解析不到，属正常，不随包分发）")
    return sorted(copied.values(), key=lambda p: p.name.lower())


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="收集 MSYS2 编译产物的非系统 DLL（msys2Pack 的等价实现）")
    ap.add_argument("-e", "--exe", required=True, type=Path, help="待打包 exe 的完整路径")
    ap.add_argument("-t", "--toolchain", default=r"C:/msys64/clang64/bin",
                    type=Path, help="MSYS2 工具链 bin 目录（DLL 来源）")
    ap.add_argument("-r", "--recursive", action="store_true",
                    help="一并扫描 exe 目录（含子目录）已有 DLL 的依赖")
    args = ap.parse_args(argv)

    try:
        copied = collect(args.exe, args.toolchain, args.recursive)
    except (FileNotFoundError, RuntimeError) as exc:
        print(f"[ERROR] {exc}")
        return 1
    for p in copied:
        print(f"    + {p.name}")
    print(f"[deps] {len(copied)} 个 DLL -> {Path(args.exe).resolve().parent}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
