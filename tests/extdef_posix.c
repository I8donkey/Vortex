/* extdef_posix.c — 供 tests/test_extdef_posix.vt 使用的最小外部 C 库。
 * runtest.ps1 在 POSIX 平台用 cc 现场编译成 libextdef_posix.so.1；
 * 签名与 .vt 中的 extdef 声明一一对应（cint / cstr）。 */
int vx_add42(int x) { return x + 42; }

const char* vx_greet(void) { return "so:vortex"; }
