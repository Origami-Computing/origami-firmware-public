"""Python 3.9 compatibility bridge for pioarduino's esptool v5.

pioarduino 54.03.21-2 bundles esptool v5.0.2, which uses PEP 604 `X | Y`
runtime annotations requiring Python 3.10+. On Python 3.10+ hosts this script
is a complete no-op. On Python 3.9 hosts it installs esptool==4.9.0 once into
`.pio/py39-esptool` and routes OBJCOPY / UPLOADER through a small CLI shim
that translates esptool v5 hyphenated subcommands/flags to v4.9 equivalents.
"""
from pathlib import Path
import subprocess
import sys

Import("env")  # noqa: F821 - supplied by SCons

if sys.version_info < (3, 10):
    tool_dir = Path(env.subst("$PROJECT_DIR")) / ".pio" / "py39-esptool"
    marker = tool_dir / "esptool" / "__init__.py"
    if not marker.is_file():
        tool_dir.mkdir(parents=True, exist_ok=True)
        subprocess.check_call([
            sys.executable, "-m", "pip", "install", "--quiet",
            "--target", str(tool_dir), "esptool==4.9.0",
        ])

    shim = tool_dir / "esptool_shim.py"
    shim_code = f"""import sys
sys.path.insert(0, {str(tool_dir)!r})
_MAP = {{
    "write-flash": "write_flash",
    "erase-flash": "erase_flash",
    "default-reset": "default_reset",
    "hard-reset": "hard_reset",
    "no-reset": "no_reset",
    "watchdog-reset": "watchdog_reset",
    "usb-reset": "usb_reset",
    "--flash-mode": "--flash_mode",
    "--flash-freq": "--flash_freq",
    "--flash-size": "--flash_size",
}}
sys.argv = [sys.argv[0]] + [_MAP.get(a, a) for a in sys.argv[1:]]
import esptool
esptool._main()
"""
    if not shim.is_file() or shim.read_text(encoding="utf-8") != shim_code:
        shim.write_text(shim_code, encoding="utf-8")

    env.Replace(OBJCOPY=str(shim), UPLOADER=str(shim))
    # Bootloader builds in a cloned SCons environment created before post: scripts.
    bootloader_bin = env.File("$BUILD_DIR/bootloader.bin")
    if bootloader_bin.has_builder():
        bootloader_bin.get_env().Replace(OBJCOPY=str(shim))
