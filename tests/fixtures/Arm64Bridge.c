// Freestanding ARM64 JNI fixture, independent of JVM and Android SDK.
typedef unsigned long Ref;
typedef union { double d; Ref ref; } Arg;
typedef void (**Table)(void);
#define CALL(slot, result, ...) ((result (*)(Table*, __VA_ARGS__))(*env)[slot])

// Exact instructions, independent of optimizer and register allocation.
__asm__(
    ".global scalar_test\nscalar_test:\n"
    "fmov d8, d0\nfcmp d8, #0.0\n"
    "cset w1, vs\ncset w2, mi\ncset w3, eq\n"
    "fcvtzs w0, d8\nret\n"
    ".global lane_test\nlane_test:\n"
    "ld1 {v3.b}[0], [x0]\nld1 {v3.b}[4], [x1]\n"
    "ld1 {v3.h}[7], [x2]\nst1 {v3.h}[7], [x3]\n"
    "umov w4, v3.s[1]\numov w5, v3.b[0]\numov x6, v3.d[1]\nret\n"
    ".global invalid_test\ninvalid_test:\n.inst 0\n");

Ref bridge_test(Table* env, Ref self, Ref target) {
    Ref cls = CALL(6, Ref, const char*)(env, "sample/Base");
    Ref field = CALL(94, Ref, Ref, const char*, const char*)(env, cls, "enabled", "Z");
    CALL(105, void, Ref, Ref, unsigned char)(env, target, field, 1);
    if (!CALL(96, unsigned char, Ref, Ref)(env, target, field)) return 0;
    if (CALL(96, unsigned char, Ref, Ref)(env, self, field)) return 0;
    if (CALL(217, int, Ref)(env, target)) return 0;
    Ref method = CALL(113, Ref, Ref, const char*, const char*)(env, cls, "scale", "(D)D");
    Arg args[2] = {{.d = 1.25}, {.ref = self}};
    args[0].d = CALL(140, double, Ref, Ref, Arg*)(env, cls, method, args);
    method = CALL(33, Ref, Ref, const char*, const char*)(env, cls, "pick", "(DLjava/lang/Object;)Ljava/lang/Object;");
    Ref result = CALL(66, Ref, Ref, Ref, Ref, Arg*)(env, target, cls, method, args);
    if (CALL(218, int, Ref)(env, target)) return 0;
    return result;
}
