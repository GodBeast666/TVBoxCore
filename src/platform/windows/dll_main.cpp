// DLL 入口：Windows 下加载/卸载时调用
#include "platform/common/platform.h"
#include "utils/logger.h"

#ifdef _WIN32
#include <windows.h>

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    (void)reserved;

    switch (reason) {
        case DLL_PROCESS_ATTACH:
            // 不需要线程级通知，禁用可减少开销
            DisableThreadLibraryCalls(module);

            tvbox::platform::ensureInitialized();
            break;

        case DLL_PROCESS_DETACH:
            // 进程退出阶段不做复杂清理，避免与 CRT 析构顺序冲突
            if (reserved == nullptr) {
                tvbox::platform::shutdown();
            }
            break;

        default:
            break;
    }
    return TRUE;
}
#endif
