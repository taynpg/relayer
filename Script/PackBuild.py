#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""relayer 一键构建 + 打包脚本（Windows / MSYS2 clang64）。

只支持一条工具链：本机与 CI 都是 **MSYS2 clang64**（clang + libc++），
没有 VS / MinGW 分支
（本项目的 C++ 环境固定在 `C:\\msys64\\clang64`，见 CONTRIBUTING.md）。

用法：
    python Script/PackBuild.py [选项]

    不给选项就逐项询问；给全了就是无人值守（CI 走这条）。

    --release / --dev      构建模式：Release（默认）/ Debug
    --pack / --no-pack     构建完是否打包（windeployqt + 收集运行库 + NSIS）
    --clean / --no-clean   是否先删构建目录（默认删）
    -y, --yes              全部采用默认值，不提问
    --root PATH            MSYS2 clang64 根目录（亦可用环境变量 MSYS2_ROOT）
    --dry-run              只打印将执行的命令
    --no-color             关闭彩色输出（管道/重定向时自动关闭）

流程：
    cmake 配置 → cmake 编译（Ninja）
      → windeployqt（Qt 运行库与插件）
      → 收集 clang64 运行库（优先 `msys2Pack`，PATH 里没有就退回
        `Script/msys2_deps.py` 的等价实现——CI 上没有 msys2Pack）
      → 拷 licenses（本项目 LICENSE + Qt LGPL + third_party 里找得到的）
      → makensis 出安装包
      → 把绿色目录压成 zip

产物：
    build-pack-release/bin/      可独立分发的目录（整个拷走就能跑）
    build-pack-release/relayer-setup-x64-v<版本>-<release|dev>-<commit>.exe
    build-pack-release/relayer-portable-x64-v<版本>-<release|dev>-<commit>.zip
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import zipfile
from dataclasses import dataclass
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
DEFAULT_ROOT = Path(r"C:\msys64\clang64")

# 三个可执行文件。GUI 是 windeployqt 的入口，其余两个各自补一次依赖
# （它们不链接 Qt，但都依赖 clang64 的 libc++/winpthread）。
GUI_EXE = "relayer.exe"
OTHER_EXES = ("relayerd.exe", "relayer-cli.exe")

DRY_RUN = False
COLOR = sys.stdout.isatty()


# ============================ 工具链 ============================

@dataclass
class Toolchain:
    """MSYS2 clang64 根目录。所有工具都从它下面按固定位置取，不猜 PATH。"""

    root: Path
    label: str = "MSYS2 clang64"

    @property
    def bin(self) -> Path:
        return self.root / "bin"

    @property
    def cmake(self) -> Path:
        return self.bin / "cmake.exe"

    @property
    def ninja(self) -> Path:
        return self.bin / "ninja.exe"

    @property
    def windeployqt(self) -> Path:
        return self.bin / "windeployqt.exe"

    def check(self) -> None:
        missing = [str(p) for p in (self.cmake, self.ninja, self.windeployqt) if not p.is_file()]
        if missing:
            die("工具链缺文件：\n  " + "\n  ".join(missing) +
                f"\n[HINT] 当前根目录 {self.root}；用 --root 或 MSYS2_ROOT 指定 MSYS2 clang64 根目录")


# ============================ 通用工具 ============================

def die(msg: str) -> None:
    print(f"[ERROR] {msg}")
    sys.exit(1)


def _read(prompt: str) -> str | None:
    """读一行；没有 stdin 可读时返回 None（调用方退回默认值）。

    不能只靠 `sys.stdin.isatty()` 判断：Windows 下把 stdin 重定向到 NUL
    时它会谎报 True，`input()` 随后抛 EOFError。CI 里这一下就是"卡住"或
    "脚本崩在最后一行"，两种都不好查。
    """
    try:
        return input(prompt)
    except EOFError:
        print()
        print("[info] 没有可读的标准输入，采用默认值")
        return None


def ask_choice(prompt: str, options: list[str], default: str) -> str:
    suffix = f"[{'/'.join(options)}，默认 {default}]"
    while True:
        ans = _read(f"{prompt} {suffix}: ")
        if ans is None:
            return default
        ans = ans.strip() or default
        if ans in options:
            return ans
        print("  无效输入，请重新选择。")


def ask_yes_no(prompt: str, default: bool) -> bool:
    d = "Y" if default else "N"
    while True:
        ans = _read(f"{prompt} [Y/n，默认 {d}]: ")
        if ans is None:
            return default
        ans = ans.strip().lower()
        if ans == "":
            return default
        if ans in ("y", "yes"):
            return True
        if ans in ("n", "no"):
            return False
        print("  请输入 y 或 n。")


def run(cmd: list, what: str, cwd: Path | None = None, env: dict | None = None,
        raw_console: bool = False) -> None:
    """执行外部命令；dry-run 只打印不执行。

    raw_console=True：子进程直接继承控制台句柄（用于 windeployqt / msys2Pack /
        makensis 这类自己 isatty() 判彩色的工具，管道会让它们关掉颜色）。
    raw_console=False（默认，用于 cmake/ninja）：经管道实时透传，把进度刷新用的
        裸回车 \\r 规范成 \\n，避免日志里出现覆盖字符。
    """
    shown = " ".join(f'"{c}"' if " " in str(c) else str(c) for c in cmd)
    prefix = "[DRY-RUN] " if DRY_RUN else "    > "
    print(f"{prefix}{shown}" + (f"   (dir={cwd})" if cwd else ""))
    if env:
        for k, v in env.items():
            if k not in os.environ or os.environ[k] != v:
                print(f"         env {k}={v}")
    if DRY_RUN:
        return

    argv = [str(c) for c in cmd]
    cwd_s = str(cwd) if cwd else None

    if raw_console and COLOR:
        try:
            code = subprocess.call(argv, cwd=cwd_s, env=env)
        except FileNotFoundError:
            die(f"{what} 未找到: {cmd[0]}")
        if code != 0:
            die(f"{what} 失败 (exit {code})")
        return

    proc = None
    pending_cr = False
    try:
        proc = subprocess.Popen(argv, cwd=cwd_s, env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
        out = sys.stdout.buffer
        assert proc.stdout is not None
        while True:
            chunk = proc.stdout.read(256)
            if not chunk:
                if pending_cr:
                    out.write(b"\n")
                break
            if pending_cr:
                # 上一块结尾是 \r：本块以 \n 开头则二者合为一个换行，否则补一个
                chunk = (b"" if chunk.startswith(b"\n") else b"\n") + chunk
                pending_cr = False
            if chunk.endswith(b"\r"):
                pending_cr = True
                chunk = chunk[:-1]
            chunk = chunk.replace(b"\r\n", b"\n").replace(b"\r", b"\n")
            if chunk:
                out.write(chunk)
                out.flush()
        code = proc.wait()
        if code != 0:
            die(f"{what} 失败 (exit {code})")
    except FileNotFoundError:
        die(f"{what} 未找到: {cmd[0]}")
    finally:
        if proc and proc.poll() is None:
            proc.kill()


def toolchain_env(tc: Toolchain) -> dict:
    """工具链 bin 前置进 PATH。"""
    env = dict(os.environ)
    if COLOR:
        env["CLICOLOR_FORCE"] = "1"
        env.pop("CLICOLOR", None)
    else:
        env["CLICOLOR"] = "0"
    cur = env.get("PATH", "")
    if os.path.normcase(str(tc.bin)) not in {os.path.normcase(p) for p in cur.split(os.pathsep) if p}:
        env["PATH"] = str(tc.bin) + os.pathsep + cur
    return env


# ============================ 交互配置 ============================

def resolve_toolchain(cli_root: str | None, interactive: bool) -> Toolchain:
    """工具链根目录：命令行 > 环境变量 > 交互询问 > 默认值。"""
    root = cli_root or os.environ.get("MSYS2_ROOT")
    if root:
        tc = Toolchain(Path(root).expanduser())
        print(f"[toolchain] {tc.label}: {tc.root}")
        return tc
    if not interactive:
        return Toolchain(DEFAULT_ROOT)

    ans = _read(f"MSYS2 clang64 根目录 [默认 {DEFAULT_ROOT}]: ")
    return Toolchain(Path(ans.strip()).expanduser() if ans and ans.strip() else DEFAULT_ROOT)


def configure(args, tc: Toolchain, interactive: bool) -> tuple[bool, bool, bool]:
    """返回 (是否 release, 是否清理, 是否打包)。args 里给了就不再问。"""
    auto = args.yes or not interactive

    if args.mode:
        is_release = args.mode == "release"
    elif auto:
        is_release = True
    else:
        is_release = ask_yes_no("是否构建 release 版本（否则 dev，Debug 配置）", True)

    if args.clean is not None:
        do_clean = args.clean
    elif auto:
        do_clean = True
    else:
        do_clean = ask_yes_no("是否先删除已存在的构建目录（全新构建）", True)

    if args.pack is not None:
        do_pack = args.pack
    elif auto:
        do_pack = True
    else:
        do_pack = ask_yes_no("构建完成后是否打包（windeployqt / 运行库 / NSIS）", True)

    print("\n------------------------------------------------------------")
    print(f" 项目根目录 : {REPO_ROOT}")
    print(f" 工具链     : {tc.label}  ({tc.root})")
    print(f" 构建模式   : {'release (Release)' if is_release else 'dev (Debug)'}")
    print(f" 构建目录   : {build_dir_of(is_release)}")
    print(f" 清理重建   : {do_clean}")
    print(f" 构建后打包 : {do_pack}")
    print("------------------------------------------------------------\n")
    return is_release, do_clean, do_pack


def build_dir_of(is_release: bool) -> Path:
    # 刻意不用 cmk 的 build / build-rel：那两个是开发用的（带测试），
    # 混用会让 package 目录里出现测试可执行文件。
    return REPO_ROOT / ("build-pack-release" if is_release else "build-pack-dev")


# ============================ 构建 ============================

def rm_tree(path: Path) -> None:
    """删构建目录；失败时给出能照做的提示，而不是一个裸的 exit 1。

    最常见的失败是"有进程正占用目录里的 exe"（relayer.exe / relayerd.exe
    还开着），Windows 上表现为 PermissionError。另一个是安全软件拦大目录删除。
    """
    try:
        shutil.rmtree(path)
    except OSError as exc:
        die(f"删除构建目录失败: {path}\n  {exc}\n"
            "[HINT] 先关掉正在跑的 relayer.exe / relayerd.exe / relayer-cli.exe，"
            "或手动删掉这个目录后再试")


def build(tc: Toolchain, is_release: bool, do_clean: bool) -> Path:
    tc.check()
    build_dir = build_dir_of(is_release)

    if do_clean and build_dir.exists():
        print(f"[build] 删除已有构建目录: {build_dir}")
        if not DRY_RUN:
            rm_tree(build_dir)
    if not DRY_RUN:
        build_dir.mkdir(parents=True, exist_ok=True)

    color_flag = "ON" if COLOR else "OFF"
    cmake_args = [
        tc.cmake,
        "-S", str(REPO_ROOT),
        "-B", str(build_dir),
        "-G", "Ninja",
        f"-DCMAKE_BUILD_TYPE={'Release' if is_release else 'Debug'}",
        f"-DCMAKE_PREFIX_PATH={tc.root}",      # Qt6 由 clang64 提供，不猜系统里的
        "-DRELAYER_BUILD_TESTS=OFF",           # 打包目录里不该出现测试可执行文件
        "-DRELAYER_WERROR=ON",
        f"-DCMAKE_COLOR_DIAGNOSTICS={color_flag}",
        "-Wno-dev",
    ]
    env = toolchain_env(tc)

    print("[build] cmake 配置")
    run(cmake_args, "cmake 配置", cwd=REPO_ROOT, env=env)

    print("[build] cmake 编译")
    run([tc.cmake, "--build", str(build_dir), "--parallel"], "cmake 编译", cwd=REPO_ROOT, env=env)
    return build_dir


# ============================ 打包 ============================

def parse_version() -> str:
    """版本号单一来源是根 CMakeLists.txt 的 project(VERSION)。"""
    text = (REPO_ROOT / "CMakeLists.txt").read_text(encoding="utf-8", errors="replace")
    m = re.search(r"project\(\s*relayer\s+VERSION\s+([0-9][0-9.]*)", text)
    if not m:
        die("无法从 CMakeLists.txt 解析 project(relayer VERSION ...)")
    return m.group(1).rstrip(".")


def git_commit() -> str:
    if DRY_RUN:
        return "dryrun00"
    try:
        out = subprocess.run(["git", "-C", str(REPO_ROOT), "rev-parse", "--short=8", "HEAD"],
                             capture_output=True, text=True, check=True)
        return out.stdout.strip() or "nogit"
    except (OSError, subprocess.CalledProcessError):
        print("[WARN] 取不到 git commit，安装包名里用 nogit")
        return "nogit"


def find_exes(build_dir: Path) -> dict[str, Path]:
    """产物固定落在 build/bin（顶层 CMakeLists 设了 RUNTIME_OUTPUT_DIRECTORY）。"""
    wanted = (GUI_EXE, *OTHER_EXES)
    if DRY_RUN:
        return {name: build_dir / "bin" / name for name in wanted}
    found: dict[str, Path] = {}
    for name in wanted:
        direct = build_dir / "bin" / name
        if direct.is_file():
            found[name] = direct
            continue
        matches = sorted(build_dir.rglob(name))     # 万一以后改成多配置目录
        if matches:
            found[name] = matches[0]
    if GUI_EXE not in found:
        die(f"在 {build_dir} 下没找到 {GUI_EXE}，构建是不是没成功？")
    return found


def collect_runtime_deps(tc: Toolchain, exes: list[Path]) -> None:
    """收集 clang64 的非系统 DLL。

    优先用 msys2Pack（本机工具，产物与它一致）；PATH 里没有就
    退回 Script/msys2_deps.py —— 两者语义相同（ntldd -R + 只复制工具链目录
    下的 DLL），CI 走的是后者，本地走前者，出的包应当一样。
    """
    msys2pack = shutil.which("msys2Pack") or shutil.which("msys2Pack.exe")
    if msys2pack:
        print(f"    使用 {msys2pack}")
        for i, exe in enumerate(exes):
            # 第一次带 -r：把 windeployqt 投放的插件目录里的 DLL 依赖也补齐
            args = [msys2pack, "-e", exe, *(("-r",) if i == 0 else ()), "-t", str(tc.bin) + os.sep]
            run(args, "msys2Pack", raw_console=True)
        return

    print("    未找到 msys2Pack，改用 Script/msys2_deps.py（等价实现）")
    sys.path.insert(0, str(SCRIPT_DIR))
    from msys2_deps import collect  # noqa: E402  (同目录脚本，延迟导入便于 --dry-run)

    if DRY_RUN:
        print(f"[DRY-RUN] collect({exes[0]}, {tc.bin}, recursive=True)")
        return
    for i, exe in enumerate(exes):
        copied = collect(exe, tc.bin, recursive=(i == 0))
        for p in copied:
            print(f"    + {p.name}")
        print(f"    {exe.name}: 补齐 {len(copied)} 个 DLL")


def copy_licenses(tc: Toolchain, bin_dir: Path) -> None:
    """把分发时必须带的许可证放进 licenses/。

    Qt 是 LGPL-3.0 动态链接，必须随包提供许可证文本；本项目自身是 MIT。
    third_party 里能找到的 LICENSE/COPYING 一并带上（vendored 的目录大多
    被裁过，找得到几个算几个，不假装齐全）。
    """
    dst = bin_dir / "licenses"
    if DRY_RUN:
        print(f"[DRY-RUN] 拷贝 licenses -> {dst}")
        return
    dst.mkdir(parents=True, exist_ok=True)

    own = REPO_ROOT / "LICENSE"
    if own.is_file():
        shutil.copy2(own, dst / "LICENSE")

    qt_lic = tc.root / "share" / "licenses" / "qt6-base" / "LGPL-3.0-only.txt"
    if qt_lic.is_file():
        shutil.copy2(qt_lic, dst / "QT_LGPL-3.0.txt")
    else:
        print(f"[WARN] 没找到 Qt 许可证: {qt_lic}")

    repo_licenses = REPO_ROOT / "licenses"     # 可选：手工维护的许可证目录
    if repo_licenses.is_dir():
        shutil.copytree(repo_licenses, dst, dirs_exist_ok=True)

    count = 0
    # 两个约定俗成的 vendored 目录都扫一遍：Third/（当前 LZ4 所在）和
    # third_party/。vendored 源码大多被裁过，找得到几个算几个，不假装齐全。
    for vendor_name in ("Third", "third_party"):
        third = REPO_ROOT / vendor_name
        third_dst = dst / vendor_name
        if not third.is_dir():
            continue
        for pattern in ("LICENSE*", "COPYING*", "license.txt"):
            for src in third.rglob(pattern):
                if not src.is_file():
                    continue
                rel = src.relative_to(third)
                out = third_dst / rel
                out.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, out)
                count += 1
    print(f"    licenses: {count} 个三方许可证 + LICENSE + QT_LGPL-3.0.txt")


def find_makensis() -> Path:
    env = os.environ.get("MAKENSIS")
    if env and Path(env).is_file():
        return Path(env)
    for cand in (r"C:\Program Files (x86)\NSIS\makensis.exe", r"C:\Program Files\NSIS\makensis.exe"):
        if Path(cand).is_file():
            return Path(cand)
    found = shutil.which("makensis")
    if found:
        return Path(found)
    die("找不到 makensis（NSIS）。装一个：\n"
        "    winget install --id NSIS.NSIS -e\n"
        "  或到 https://nsis.sourceforge.io/ 下载；装在非默认目录时用环境变量 MAKENSIS 指定。")


def pack(build_dir: Path, tc: Toolchain, is_release: bool) -> tuple[Path, Path]:
    print(f"[pack 1/6] 查找产物")
    exes = find_exes(build_dir)
    gui_exe = exes[GUI_EXE]
    bin_dir = gui_exe.parent
    print(f"    bin dir: {bin_dir}")
    for name, path in exes.items():
        print(f"    {name}: {path.stat().st_size if not DRY_RUN else 0} 字节")

    print("[pack 2/6] windeployqt 部署 Qt 运行库")
    run([tc.windeployqt, "--release" if is_release else "--debug", gui_exe],
        "windeployqt", raw_console=True)

    print("[pack 3/6] 收集 clang64 运行库")
    collect_runtime_deps(tc, [exes[n] for n in (GUI_EXE, *(n for n in OTHER_EXES if n in exes))])

    print("[pack 4/6] 拷贝 licenses")
    copy_licenses(tc, bin_dir)

    print("[pack 5/6] 生成安装包")
    version = parse_version()
    commit = git_commit()
    build_mark = "release" if is_release else "dev"
    print(f"    version: {version}  mark: {build_mark}  commit: {commit}")

    makensis = find_makensis()
    run([
        makensis,
        f"/DSRC_BIN_DIR={bin_dir}",
        f"/DOUT_DIR={build_dir}",
        f"/DPRODUCT_VERSION={version}",
        f"/DBUILD_MARK={build_mark}",
        f"/DCOMMIT_ID={commit}",
        f"/DICON_DIR={REPO_ROOT / 'app' / 'Resource'}",
        SCRIPT_DIR / "relayer.nsi",
    ], "makensis", raw_console=True)

    setup = build_dir / f"relayer-setup-x64-v{version}-{build_mark}-{commit}.exe"

    print("[pack 6/6] 生成绿色版 zip")
    portable = make_portable_zip(bin_dir, build_dir, version, build_mark, commit)
    return setup, portable


def make_portable_zip(bin_dir: Path, build_dir: Path, version: str, build_mark: str, commit: str) -> Path:
    """把绿色目录压成单个 zip。

    顶层带一个版本目录（`relayer-v2.0.0/`）：解压出来是一整份，不会散在
    下载目录里。压缩用 deflate 的默认档——Qt 的 DLL 压得动大半，再往上
    提档只多花时间、体积几乎不变。
    """
    out = build_dir / f"relayer-portable-x64-v{version}-{build_mark}-{commit}.zip"
    if DRY_RUN:
        print(f"[DRY-RUN] zip {bin_dir} -> {out}")
        return out

    top = f"relayer-v{version}"
    files = sorted(p for p in bin_dir.rglob("*") if p.is_file())
    if not files:
        die(f"{bin_dir} 是空的，没什么可压的")

    if out.exists():
        out.unlink()
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for path in files:
            # as_posix()：zip 内路径分隔符必须是正斜杠，Windows 的反斜杠
            # 在部分解压工具里会被当成文件名字符。
            zf.write(path, f"{top}/{path.relative_to(bin_dir).as_posix()}")

    raw = sum(p.stat().st_size for p in files)
    print(f"    {len(files)} 个文件  {raw / 1048576:.1f} MiB -> {out.stat().st_size / 1048576:.1f} MiB")
    return out


# ============================ 入口 ============================

def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="relayer 构建 + 打包（Windows / MSYS2 clang64）",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="不给 --release/--dev 等选项时逐项询问；CI 用 --release --pack --yes。",
    )
    group = ap.add_mutually_exclusive_group()
    group.add_argument("--release", dest="mode", action="store_const", const="release",
                       help="构建 Release（默认）")
    group.add_argument("--dev", dest="mode", action="store_const", const="dev",
                       help="构建 Debug")
    pack_group = ap.add_mutually_exclusive_group()
    pack_group.add_argument("--pack", dest="pack", action="store_true", default=None,
                            help="构建后打包出安装包")
    pack_group.add_argument("--no-pack", dest="pack", action="store_false",
                            help="只构建，不打包")
    clean_group = ap.add_mutually_exclusive_group()
    clean_group.add_argument("--clean", dest="clean", action="store_true", default=None,
                             help="先删除已有构建目录（默认）")
    clean_group.add_argument("--no-clean", dest="clean", action="store_false",
                             help="增量构建")
    ap.add_argument("-y", "--yes", action="store_true", help="全部采用默认值，不提问")
    ap.add_argument("--root", default=None, help="MSYS2 clang64 根目录（亦可用 MSYS2_ROOT）")
    ap.add_argument("--dry-run", action="store_true", help="只打印将执行的命令")
    ap.add_argument("--no-color", action="store_true", help="关闭彩色输出")
    return ap.parse_args(argv)


def fix_console_encoding() -> None:
    """让中文输出不因终端代码页而崩。

    Windows 终端代码页决定 sys.stdout 的编码：中文系统是 cp936（编得了中文），
    英文系统是 cp437/cp1252（编不了）。后者下本脚本第一句带中文的 print 就抛
    UnicodeEncodeError——在 CI 上表现为"打包步骤莫名失败、日志停在一条分隔线
    后面"，本地永远复现不了（本机是中文代码页）。

    能编码中文就什么都不改（本地控制台照旧）；编不了才切 UTF-8，并让个别
    编不了的字符转义而不是抛异常。MSYS2 的管道与终端都按 UTF-8 解释，
    所以切过去日志反而读得懂。
    """
    for stream in (sys.stdout, sys.stderr):
        enc = getattr(stream, "encoding", None) or "ascii"
        try:
            "项目".encode(enc)
            stream.reconfigure(errors="backslashreplace")
        except UnicodeEncodeError:
            try:
                stream.reconfigure(encoding="utf-8", errors="backslashreplace")
            except (AttributeError, ValueError, OSError):
                pass
        except (AttributeError, ValueError, OSError, LookupError):
            pass


def require_windows_python() -> None:
    """挡住"用 MSYS2 的 POSIX python 跑"这种误用。

    MSYS2 里有两个 python：clang64 的 native 版（`$MSYS2_ROOT/bin/python.exe`）
    和 MSYS 的 POSIX 版（`/usr/bin/python`）。后者的 os.name 是 "posix"，
    它把 `C:/msys64/...` 当相对路径，`Path.is_file()` 对任何 Windows 绝对
    路径都返回假——表现是"工具链缺文件"，而 cmake 明明就在那个目录里，
    很难第一时间往路径语义上想。
    """
    if os.name != "nt":
        die("这个脚本要在 Windows 上用 clang64 的 native python 跑。\n"
            "  当前是 MSYS2 的 POSIX python（os.name=posix），它认不出 C:/... 这样的\n"
            "  Windows 绝对路径，会把工具链误判成缺文件。\n"
            '  改用: "$MSYS2_ROOT/bin/python.exe" Script/PackBuild.py ...')


def main(argv: list[str] | None = None) -> None:
    global DRY_RUN, COLOR
    args = parse_args(argv)
    DRY_RUN = args.dry_run
    fix_console_encoding()
    require_windows_python()
    if args.no_color or not sys.stdout.isatty():
        COLOR = False

    # 非交互终端（CI / 输出重定向）没有 stdin 可读：不把 --yes 补上就会
    # 卡在 input() 上等一个永远不来的回车。这是"线上自动构建挂住"的
    # 典型死法，所以在这里统一兜住，而不是指望调用方记得加 --yes。
    interactive = sys.stdin.isatty()
    if not interactive and not args.yes:
        print("[info] 非交互终端，按 --yes 处理（全部采用默认值）")
        args.yes = True

    tc = resolve_toolchain(args.root, interactive)
    is_release, do_clean, do_pack = configure(args, tc, interactive)

    build_dir = build(tc, is_release, do_clean)

    if do_pack:
        setup, portable = pack(build_dir, tc, is_release)
        print(f"\n安装包  : {setup}")
        print(f"绿色版  : {portable}")
        print(f"绿色目录: {build_dir / 'bin'}")
    else:
        print(f"\n构建完成: {build_dir / 'bin'}")
    print("\n全部完成。")


if __name__ == "__main__":
    main()
