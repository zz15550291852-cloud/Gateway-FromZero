"""双工程编译、合并 factory_merged.bin 与 ST-LINK 一键烧录工具。

用法示例：
  python tools/merge_and_flash.py --build
  python tools/merge_and_flash.py --build --patch 1
  python tools/merge_and_flash.py --build --patch 2 --simulate-crash
  python tools/merge_and_flash.py --build --flash
"""

import argparse
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import zlib

APP_ROOT = Path(__file__).resolve().parent.parent
BOOT_ROOT = APP_ROOT.parent / "Gateway_Bootloader"

MAKE_EXE = Path(
    os.environ.get("STM32CUBEIDE_PLUGINS_DIR", r"C:\ST\STM32CubeIDE\STM32CubeIDE\plugins")
    r"\com.st.stm32cube.ide.mcu.externaltools.make.win32_2.2.0.202409170845\tools\bin\make.exe"
)
GCC_BIN = Path(
    os.environ.get("STM32CUBEIDE_PLUGINS_DIR", r"C:\ST\STM32CubeIDE\STM32CubeIDE\plugins")
    r"\com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.13.3.rel1.win32_1.0.0.202411081344\tools\bin"
)
OBJCOPY_EXE = GCC_BIN / "arm-none-eabi-objcopy.exe"
PROGRAMMER_CLI = Path(
    os.environ.get("STM32CUBEIDE_PLUGINS_DIR", r"C:\ST\STM32CubeIDE\STM32CubeIDE\plugins")
    r"\com.st.stm32cube.ide.mcu.externaltools.cubeprogrammer.win32_2.2.200.202503041107\tools\bin\STM32_Programmer_CLI.exe"
)

BOOT_MAX_SIZE = 48 * 1024
APP_OFFSET = 0x10000
APP_ADDR = 0x08010000
APP_MAX_SIZE = 512 * 1024


def build_env():
    import os

    env = os.environ.copy()
    env["PATH"] = f"{MAKE_EXE.parent};{GCC_BIN};{env.get('PATH', '')}"
    return env


def run_cmd(cmd, cwd, env):
    print(f"[RUN] ({cwd}) {' '.join(str(x) for x in cmd)}")
    subprocess.run([str(x) for x in cmd], cwd=str(cwd), env=env, check=True)


def check_vector_table(bin_data: bytes, expected_reset_base: int, limit_size: int, label: str):
    if len(bin_data) < 8:
        raise RuntimeError(f"{label} image too small: {len(bin_data)} bytes")
    sp, reset = struct.unpack_from("<II", bin_data, 0)
    if not (0x20000400 <= sp <= 0x20020000 and (sp & 0x3) == 0):
        raise RuntimeError(f"{label} invalid SP: 0x{sp:08X}")
    if not (expected_reset_base <= reset < expected_reset_base + limit_size and (reset & 0x1) == 1):
        raise RuntimeError(f"{label} invalid Reset_Handler: 0x{reset:08X}")
    crc = zlib.crc32(bin_data) & 0xFFFFFFFF
    print(f"[OK] {label}: size={len(bin_data)} bytes, SP=0x{sp:08X}, Reset=0x{reset:08X}, CRC32=0x{crc:08X}")


def update_config_overrides(major: int | None, minor: int | None, patch: int | None, simulate_crash: bool):
    """通过临时改写 gateway_config.h 注入指定版本号与崩溃测试开关（支持任意基准版本）。"""
    cfg_path = APP_ROOT / "Core" / "Inc" / "gateway_config.h"
    original = cfg_path.read_text(encoding="utf-8")
    updated = original

    patterns = []
    if major is not None:
        patterns.append((r"(#define\s+GATEWAY_APP_VERSION_MAJOR\s+)\d+U?", rf"\g<1>{major}U"))
    if minor is not None:
        patterns.append((r"(#define\s+GATEWAY_APP_VERSION_MINOR\s+)\d+U?", rf"\g<1>{minor}U"))
    if patch is not None:
        patterns.append((r"(#define\s+GATEWAY_APP_VERSION_PATCH\s+)\d+U?", rf"\g<1>{patch}U"))
    if simulate_crash:
        patterns.append((r"(#define\s+GATEWAY_OTA_SIMULATE_CRASH\s+)\d+", r"\g<1>1"))

    for pat, repl in patterns:
        updated, count = re.subn(pat, repl, updated)
        if count != 1:
            raise RuntimeError(f"Expected macro pattern once in gateway_config.h: {pat}")

    cfg_path.write_text(updated, encoding="utf-8")
    return cfg_path, original


def build_projects(args):
    env = build_env()
    if not args.skip_boot:
        run_cmd([MAKE_EXE, "-j4", "all"], BOOT_ROOT, env)

    cfg_path = None
    original_cfg = None
    override_needed = (
        args.major is not None
        or args.minor is not None
        or args.patch is not None
        or args.simulate_crash
    )
    try:
        if override_needed:
            cfg_path, original_cfg = update_config_overrides(
                args.major, args.minor, args.patch, args.simulate_crash
            )
            for name in ("gateway_ota.o", "main.o", "network_task.o", "sample_task.o"):
                (APP_ROOT / "Debug" / "Core" / "Src" / name).unlink(missing_ok=True)
        run_cmd([MAKE_EXE, "-j8", "all"], APP_ROOT / "Debug", env)
        app_elf = APP_ROOT / "Debug" / "Gateway_FromZero.elf"
        app_bin = APP_ROOT / "Debug" / "Gateway_FromZero.bin"
        run_cmd([OBJCOPY_EXE, "-O", "binary", "-S", app_elf, app_bin], APP_ROOT / "Debug", env)

        if args.out_bin:
            out_path = Path(args.out_bin)
            out_path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(app_bin, out_path)
            print(f"[OK] Copied OTA App binary -> {out_path}")
    finally:
        if cfg_path is not None and original_cfg is not None:
            cfg_path.write_text(original_cfg, encoding="utf-8")
            for name in ("gateway_ota.o", "main.o", "network_task.o", "sample_task.o"):
                (APP_ROOT / "Debug" / "Core" / "Src" / name).unlink(missing_ok=True)
            # 恢复头文件后重新编译受影响目标，保持源码工作区与默认产物一致
            if args.restore_clean_build:
                run_cmd([MAKE_EXE, "-j8", "all"], APP_ROOT / "Debug", env)
                app_elf = APP_ROOT / "Debug" / "Gateway_FromZero.elf"
                app_bin = APP_ROOT / "Debug" / "Gateway_FromZero.bin"
                run_cmd([OBJCOPY_EXE, "-O", "binary", "-S", app_elf, app_bin], APP_ROOT / "Debug", env)


def merge_binaries(merged_out: Path):
    boot_bin_path = BOOT_ROOT / "build" / "Gateway_Bootloader.bin"
    app_bin_path = APP_ROOT / "Debug" / "Gateway_FromZero.bin"
    if not boot_bin_path.exists():
        raise FileNotFoundError(f"Missing Bootloader bin: {boot_bin_path}")
    if not app_bin_path.exists():
        raise FileNotFoundError(f"Missing App bin: {app_bin_path}")

    boot_data = boot_bin_path.read_bytes()
    app_data = app_bin_path.read_bytes()

    if len(boot_data) > BOOT_MAX_SIZE:
        raise RuntimeError(f"Bootloader exceeds 48KB limit: {len(boot_data)} bytes")
    if len(app_data) > APP_MAX_SIZE:
        raise RuntimeError(f"App exceeds 512KB limit: {len(app_data)} bytes")

    check_vector_table(boot_data, 0x08000000, BOOT_MAX_SIZE, "Bootloader")
    check_vector_table(app_data, APP_ADDR, APP_MAX_SIZE, "App")

    merged = bytearray([0xFF] * (APP_OFFSET + len(app_data)))
    merged[0:len(boot_data)] = boot_data
    merged[APP_OFFSET:APP_OFFSET + len(app_data)] = app_data

    merged_out.parent.mkdir(parents=True, exist_ok=True)
    merged_out.write_bytes(bytes(merged))
    print(f"[OK] Merged factory image -> {merged_out} ({len(merged)} bytes)")
    return merged_out


def flash_merged(merged_path: Path):
    run_cmd(
        [
            PROGRAMMER_CLI,
            "-c",
            "port=SWD",
            "freq=1000",
            "-w",
            str(merged_path),
            "0x08000000",
            "-v",
            "-rst",
        ],
        APP_ROOT,
        build_env(),
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", action="store_true", help="编译 Bootloader 和 App 并生成 .bin")
    parser.add_argument("--skip-boot", action="store_true", help="跳过 Bootloader 编译")
    parser.add_argument("--flash", action="store_true", help="使用 ST-LINK 烧录合并镜像到 0x08000000")
    parser.add_argument("--major", type=int, default=None)
    parser.add_argument("--minor", type=int, default=None)
    parser.add_argument("--patch", type=int, default=None)
    parser.add_argument("--simulate-crash", action="store_true", help="生成开机 3.5s 自动崩溃重启测试包")
    parser.add_argument("--out-bin", help="将编译后的 App .bin 另存为指定路径（适合生成 OTA 测试包）")
    parser.add_argument("--restore-clean-build", action="store_true", help="若注入了测试版本宏，生成测试包后还原默认编译产物")
    parser.add_argument(
        "--merged-out",
        default=str(APP_ROOT / "Debug" / "factory_merged.bin"),
        help="合并后的出厂镜像输出路径",
    )
    args = parser.parse_args()

    if args.build:
        build_projects(args)
    merged_path = merge_binaries(Path(args.merged_out))
    if args.flash:
        flash_merged(merged_path)


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print(f"[ERROR] {exc}", file=sys.stderr)
        sys.exit(1)
