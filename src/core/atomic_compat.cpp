#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <stdbool.h>

// GCC 14 Xtensa emits a call to __atomic_test_and_set for std::atomic_flag::test_and_set
// because Xtensa's s32c1i operates on 32-bit aligned words rather than single bytes.
// Guard the byte read-modify-write with a FreeRTOS dual-core spinlock.
namespace {
portMUX_TYPE s_atomicFlagMux = portMUX_INITIALIZER_UNLOCKED;
}

extern "C" bool __atomic_test_and_set(volatile void* ptr, int) {
    auto* byte = static_cast<volatile unsigned char*>(ptr);
    portENTER_CRITICAL(&s_atomicFlagMux);
    const bool prev = (*byte != 0);
    *byte = 1;
    portEXIT_CRITICAL(&s_atomicFlagMux);
    return prev;
}
