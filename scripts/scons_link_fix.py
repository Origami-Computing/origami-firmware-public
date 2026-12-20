"""Build-environment shims for PlatformIO Core 6.2 + Hybrid ESP-IDF 5.4 / GCC 14.

1. SCons 4.11's SMARTLINK callback imports SCons.Tool.FortranCommon, which
   PlatformIO's stripped tool-scons archive omits. Providing a minimal stub in
   sys.modules unblocks linking both firmware.elf and bootloader.elf.
2. STM32duino's LSM6DSLSensor.cpp includes Arduino.h (lwIP's uint32_t u32_t)
   before LSM6DSL_ACC_GYRO_Driver.h (unsigned int u32_t), which conflicts on
   GCC 14 Xtensa where uint32_t is unsigned long. A generated build-dir wrapper
   defines __ARCHDEP__TYPES before forwarding to LSM6DSLSensor.cpp without
   modifying third-party packages.
"""
from pathlib import Path
import sys
import types

Import("env")  # noqa: F821 - supplied by SCons

if "SCons.Tool.FortranCommon" not in sys.modules:
    stub = types.ModuleType("SCons.Tool.FortranCommon")
    stub.isfortran = lambda _env, _source: False
    sys.modules["SCons.Tool.FortranCommon"] = stub

env.Replace(LINK="$CXX")


def _patch_lsm6dsl_cpp(build_env, node):
    src = Path(node.srcnode().get_abspath())
    out_dir = Path(build_env.subst("$BUILD_DIR")) / "lsm6dsl-compat"
    out_dir.mkdir(parents=True, exist_ok=True)
    wrapper = out_dir / "LSM6DSLSensor.cpp"
    content = (
        "#include <Arduino.h>\n"
        "#ifndef __ARCHDEP__TYPES\n"
        "#define __ARCHDEP__TYPES\n"
        "typedef int32_t i32_t;\n"
        "typedef int16_t i16_t;\n"
        "typedef int8_t i8_t;\n"
        "#endif\n"
        f'#include "{src.as_posix()}"\n'
    )
    if not wrapper.exists() or wrapper.read_text(encoding="utf-8") != content:
        wrapper.write_text(content, encoding="utf-8")
    return build_env.File(str(wrapper))


def _patch_websockets_client_cpp(build_env, node):
    src = Path(node.srcnode().get_abspath())
    out_dir = Path(build_env.subst("$BUILD_DIR")) / "websockets-compat"
    out_dir.mkdir(parents=True, exist_ok=True)
    wrapper = out_dir / "WebSocketsClient.cpp"
    content = (
        '#include "WebSockets.h"\n'
        '#include "WebSocketsClient.h"\n'
        '#include "core/watchdog.h"\n'
        '#if defined(ESP32)\n'
        'class OrigamiWsTcpClient final : public WiFiClient {\n'
        'public:\n'
        "  using WiFiClient::connect;\n"
        "  size_t write(uint8_t b) override { return write(&b, 1); }\n"
        "  int connect(const char* host, uint16_t port, int32_t timeout) override {\n"
        '    core::watchdog::feed();\n'
        '    const int32_t bounded = (timeout > 4000) ? 4000 : timeout;\n'
        '    const int res = WiFiClient::connect(host, port, bounded);\n'
        '    lastFeedMs_ = millis();\n'
        '    core::watchdog::feed();\n'
        '    return res;\n'
        '  }\n'
        '  size_t write(const uint8_t* buf, size_t size) override {\n'
        '    core::watchdog::feed();\n'
        '    const size_t res = WiFiClient::write(buf, size);\n'
        '    lastFeedMs_ = millis();\n'
        '    core::watchdog::feed();\n'
        '    return res;\n'
        '  }\n'
        '  int available() override {\n'
        '    const uint32_t now = millis();\n'
        '    if (uint32_t(now - lastFeedMs_) >= 250u) {\n'
        '      lastFeedMs_ = now;\n'
        '      core::watchdog::feed();\n'
        '    }\n'
        '    return WiFiClient::available();\n'
        '  }\n'
        'private:\n'
        '  uint32_t lastFeedMs_ = 0;\n'
        '};\n'
        '#undef WEBSOCKETS_NETWORK_CLASS\n'
        '#define WEBSOCKETS_NETWORK_CLASS OrigamiWsTcpClient\n'
        '#if defined(HAS_SSL)\n'
        'class OrigamiWsSslClient final : public WiFiClientSecure {\n'
        'public:\n'
        '  OrigamiWsSslClient() { setHandshakeTimeout(8); }\n'
        "  using WiFiClientSecure::connect;\n"
        "  size_t write(uint8_t b) override { return write(&b, 1); }\n"
        "  int connect(const char* host, uint16_t port, int32_t timeout) override {\n"
        '    core::watchdog::feed();\n'
        '    const int32_t bounded = (timeout > 4000) ? 4000 : timeout;\n'
        '    const int res = WiFiClientSecure::connect(host, port, bounded);\n'
        '    lastFeedMs_ = millis();\n'
        '    core::watchdog::feed();\n'
        '    return res;\n'
        '  }\n'
        '  size_t write(const uint8_t* buf, size_t size) override {\n'
        '    core::watchdog::feed();\n'
        '    const size_t res = WiFiClientSecure::write(buf, size);\n'
        '    lastFeedMs_ = millis();\n'
        '    core::watchdog::feed();\n'
        '    return res;\n'
        '  }\n'
        '  int available() override {\n'
        '    const uint32_t now = millis();\n'
        '    if (uint32_t(now - lastFeedMs_) >= 250u) {\n'
        '      lastFeedMs_ = now;\n'
        '      core::watchdog::feed();\n'
        '    }\n'
        '    return WiFiClientSecure::available();\n'
        '  }\n'
        'private:\n'
        '  uint32_t lastFeedMs_ = 0;\n'
        '};\n'
        '#undef WEBSOCKETS_NETWORK_SSL_CLASS\n'
        '#define WEBSOCKETS_NETWORK_SSL_CLASS OrigamiWsSslClient\n'
        '#endif\n'
        '#endif\n'
        f'#include "{src.as_posix()}"\n'
    )
    if not wrapper.exists() or wrapper.read_text(encoding="utf-8") != content:
        wrapper.write_text(content, encoding="utf-8")
    return build_env.File(str(wrapper))


env.AddBuildMiddleware(_patch_lsm6dsl_cpp, "*/STM32duino LSM6DSL/src/LSM6DSLSensor.cpp")
env.AddBuildMiddleware(_patch_websockets_client_cpp, "*/WebSockets/src/WebSocketsClient.cpp")
