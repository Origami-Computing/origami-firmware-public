// Hardened C-ABI symbol export surface for dynamically loaded .kapp ELFs (F04).
//
// Security invariants:
//   - ZERO C++-mangled (`_Z*`) firmware symbol exports.
//   - ZERO raw heap/OS bypasses (`malloc`, `free`, `realloc`, `heap_caps_*`, `delay`, `Serial`).
//   - All firmware access flows exclusively through `kami_kapp_abi_v1`.
//   - Only stateless compiler-rt float helpers, stack canary, and pure libc/libm
//     primitives are exposed alongside `kami_kapp_abi_v1`.
extern "C" char kappAbiExport0[] asm("kami_kapp_abi_v1");

extern "C" char kappRuntimeSym0[]  asm("__divdf3");
extern "C" char kappRuntimeSym1[]  asm("__divsf3");
extern "C" char kappRuntimeSym2[]  asm("__extendsfdf2");
extern "C" char kappRuntimeSym3[]  asm("__floatundidf");
extern "C" char kappRuntimeSym4[]  asm("__floatunsidf");
extern "C" char kappRuntimeSym5[]  asm("__stack_chk_fail");
extern "C" char kappRuntimeSym6[]  asm("__stack_chk_guard");
extern "C" char kappRuntimeSym7[]  asm("__truncdfsf2");
extern "C" char kappRuntimeSym8[]  asm("atan2f");
extern "C" char kappRuntimeSym9[]  asm("ceilf");
extern "C" char kappRuntimeSym10[] asm("cosf");
extern "C" char kappRuntimeSym11[] asm("floorf");
extern "C" char kappRuntimeSym12[] asm("fmaxf");
extern "C" char kappRuntimeSym13[] asm("fminf");
extern "C" char kappRuntimeSym14[] asm("fmodf");
extern "C" char kappRuntimeSym15[] asm("memcpy");
extern "C" char kappRuntimeSym16[] asm("memset");
extern "C" char kappRuntimeSym17[] asm("roundf");
extern "C" char kappRuntimeSym18[] asm("sinf");
extern "C" char kappRuntimeSym19[] asm("snprintf");
extern "C" char kappRuntimeSym20[] asm("sqrtf");
extern "C" char kappRuntimeSym21[] asm("strcmp");
extern "C" char kappRuntimeSym22[] asm("strlcpy");
extern "C" char kappRuntimeSym23[] asm("strlen");
extern "C" char kappRuntimeSym24[] asm("strncmp");
extern "C" char kappRuntimeSym25[] asm("tanf");
extern "C" char kappRuntimeSym26[] asm("acosf");
extern "C" char kappRuntimeSym27[] asm("asinf");
extern "C" char kappRuntimeSym28[] asm("expf");
extern "C" char kappRuntimeSym29[] asm("fabsf");
extern "C" char kappRuntimeSym30[] asm("log10f");
extern "C" char kappRuntimeSym31[] asm("lroundf");
extern "C" char kappRuntimeSym32[] asm("atanf");
extern "C" char kappRuntimeSym33[] asm("logf");
extern "C" char kappRuntimeSym34[] asm("strcpy");

static const esp_elfsym kSymbols[] = {
    {"kami_kapp_abi_v1",  reinterpret_cast<void*>(kappAbiExport0)},
    {"__divdf3",          reinterpret_cast<void*>(kappRuntimeSym0)},
    {"__divsf3",          reinterpret_cast<void*>(kappRuntimeSym1)},
    {"__extendsfdf2",     reinterpret_cast<void*>(kappRuntimeSym2)},
    {"__floatundidf",     reinterpret_cast<void*>(kappRuntimeSym3)},
    {"__floatunsidf",     reinterpret_cast<void*>(kappRuntimeSym4)},
    {"__stack_chk_fail",  reinterpret_cast<void*>(kappRuntimeSym5)},
    {"__stack_chk_guard", reinterpret_cast<void*>(kappRuntimeSym6)},
    {"__truncdfsf2",      reinterpret_cast<void*>(kappRuntimeSym7)},
    {"acosf",             reinterpret_cast<void*>(kappRuntimeSym26)},
    {"asinf",             reinterpret_cast<void*>(kappRuntimeSym27)},
    {"atan2f",            reinterpret_cast<void*>(kappRuntimeSym8)},
    {"atanf",             reinterpret_cast<void*>(kappRuntimeSym32)},
    {"ceilf",             reinterpret_cast<void*>(kappRuntimeSym9)},
    {"cosf",              reinterpret_cast<void*>(kappRuntimeSym10)},
    {"expf",              reinterpret_cast<void*>(kappRuntimeSym28)},
    {"fabsf",             reinterpret_cast<void*>(kappRuntimeSym29)},
    {"floorf",            reinterpret_cast<void*>(kappRuntimeSym11)},
    {"fmaxf",             reinterpret_cast<void*>(kappRuntimeSym12)},
    {"fminf",             reinterpret_cast<void*>(kappRuntimeSym13)},
    {"fmodf",             reinterpret_cast<void*>(kappRuntimeSym14)},
    {"log10f",            reinterpret_cast<void*>(kappRuntimeSym30)},
    {"logf",              reinterpret_cast<void*>(kappRuntimeSym33)},
    {"lroundf",           reinterpret_cast<void*>(kappRuntimeSym31)},
    {"memcpy",            reinterpret_cast<void*>(kappRuntimeSym15)},
    {"memset",            reinterpret_cast<void*>(kappRuntimeSym16)},
    {"roundf",            reinterpret_cast<void*>(kappRuntimeSym17)},
    {"sinf",              reinterpret_cast<void*>(kappRuntimeSym18)},
    {"snprintf",          reinterpret_cast<void*>(kappRuntimeSym19)},
    {"sqrtf",             reinterpret_cast<void*>(kappRuntimeSym20)},
    {"strcmp",            reinterpret_cast<void*>(kappRuntimeSym21)},
    {"strcpy",            reinterpret_cast<void*>(kappRuntimeSym34)},
    {"strlcpy",           reinterpret_cast<void*>(kappRuntimeSym22)},
    {"strlen",            reinterpret_cast<void*>(kappRuntimeSym23)},
    {"strncmp",           reinterpret_cast<void*>(kappRuntimeSym24)},
    {"tanf",              reinterpret_cast<void*>(kappRuntimeSym25)},
    {nullptr,             nullptr},
};
