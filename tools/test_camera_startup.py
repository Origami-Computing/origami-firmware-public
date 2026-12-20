"""Compile the production camera HAL with host SDK doubles and inject failures."""
from pathlib import Path
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
compiler = shutil.which("clang++") or shutil.which("g++")
if not compiler:
    raise SystemExit("Install a host C++ compiler (clang++ or g++).")
with tempfile.TemporaryDirectory(prefix="camera-startup-") as directory:
    temp = Path(directory)
    stubs = temp / "stubs"
    (stubs / "hal").mkdir(parents=True)
    (stubs / "hal" / "hal_bus.h").write_text(
        '#pragma once\n'
        '#include "camera_test_sdk.h"\n'
        'namespace hal { namespace bus {\n'
        'inline void pauseWire1ForCamera() {}\n'
        'inline void resumeWire1AfterCamera() {}\n'
        '} }\n'
    )
    (stubs / "hal" / "hal_audio.h").write_text(
        '#pragma once\n'
        'namespace hal { namespace audio {\n'
        'inline void prepareForCameraWire1Pause() {}\n'
        '} }\n'
    )
    binary = temp / "camera-startup"
    subprocess.run([
        compiler, "-std=c++11", "-Wall", "-Wextra",
        "-I", str(stubs),
        "-I", str(root / "test/camera_host/stubs"),
        "-I", str(root / "include"),
        str(root / "src/hal/hal_camera.cpp"),
        str(root / "test/camera_host/test_main.cpp"),
        "-o", str(binary),
    ], check=True)
    subprocess.run([str(binary)], check=True)
