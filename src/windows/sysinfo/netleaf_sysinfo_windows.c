#ifdef _WIN32
    #include "netleaf.h"
    #include <windows.h>
    #include <tchar.h>
    #include <stdio.h>
    #include <string.h>
    #include <stdlib.h>

    static nl_ram_unit_t ram_unit = NL_RAM_UNIT_BINARY;
    static SRWLOCK info_lock = SRWLOCK_INIT;
    #define SYS_LOCK() AcquireSRWLockExclusive(&info_lock)
    #define SYS_UNLOCK() ReleaseSRWLockExclusive(&info_lock)
    #include "common/nl_sysinfo_cache.inc.c"

    static void collect_sys_info(nl_sys_snapshot* out) {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4996)
#endif
        OSVERSIONINFOEX osvi;
        ZeroMemory(&osvi, sizeof(OSVERSIONINFOEX));
        osvi.dwOSVersionInfoSize = sizeof(OSVERSIONINFOEX);

        if (GetVersionEx((LPOSVERSIONINFO)&osvi)) {
            if (osvi.dwMajorVersion == 10 && osvi.dwMinorVersion == 0) {
                snprintf(out->os_name, sizeof(out->os_name), "Windows 10/11 %lu.%lu",
                         osvi.dwMajorVersion, osvi.dwMinorVersion);
            } else if (osvi.dwMajorVersion == 6 && osvi.dwMinorVersion == 3) {
                snprintf(out->os_name, sizeof(out->os_name), "Windows 8.1");
            } else if (osvi.dwMajorVersion == 6 && osvi.dwMinorVersion == 2) {
                snprintf(out->os_name, sizeof(out->os_name), "Windows 8");
            } else if (osvi.dwMajorVersion == 6 && osvi.dwMinorVersion == 1) {
                snprintf(out->os_name, sizeof(out->os_name), "Windows 7");
            } else {
                snprintf(out->os_name, sizeof(out->os_name), "Windows %lu.%lu",
                         osvi.dwMajorVersion, osvi.dwMinorVersion);
            }
        } else {
            snprintf(out->os_name, sizeof(out->os_name), "Windows");
        }
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

        SYSTEM_INFO si;
        GetNativeSystemInfo(&si);
        switch (si.wProcessorArchitecture) {
            case PROCESSOR_ARCHITECTURE_AMD64:
                snprintf(out->architecture, sizeof(out->architecture), "x64");
                break;
            case PROCESSOR_ARCHITECTURE_INTEL:
                snprintf(out->architecture, sizeof(out->architecture), "x86");
                break;
            case PROCESSOR_ARCHITECTURE_ARM:
                snprintf(out->architecture, sizeof(out->architecture), "ARM");
                break;
            case PROCESSOR_ARCHITECTURE_ARM64:
                snprintf(out->architecture, sizeof(out->architecture), "ARM64");
                break;
            default:
                snprintf(out->architecture, sizeof(out->architecture), "unknown");
        }

        HKEY hKey;
        if (RegOpenKeyEx(HKEY_LOCAL_MACHINE,
                         "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                         0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            char buffer[256];
            DWORD size = sizeof(buffer);
            if (RegQueryValueEx(hKey, "ProcessorNameString", NULL, NULL,
                               (LPBYTE)buffer, &size) == ERROR_SUCCESS) {
                // BUG-304: RegQueryValueEx 不保证写终止符，按实读字节数补 0
                // （size 不能超过 buffer 容量），再用 snprintf 截断到 out->cpu_model 大小
                if (size >= (DWORD)sizeof(buffer)) {
                    buffer[sizeof(buffer) - 1] = '\0';
                } else {
                    buffer[size] = '\0';
                }
                snprintf(out->cpu_model, sizeof(out->cpu_model), "%s", buffer);
            } else {
                snprintf(out->cpu_model, sizeof(out->cpu_model), "unknown");
            }
            RegCloseKey(hKey);
        } else {
            snprintf(out->cpu_model, sizeof(out->cpu_model), "unknown");
        }

        MEMORYSTATUSEX memInfo;
        memInfo.dwLength = sizeof(MEMORYSTATUSEX);
        if (GlobalMemoryStatusEx(&memInfo)) {
            out->total_ram = (int64_t)memInfo.ullTotalPhys;
        } else {
            out->total_ram = 0;
        }

        snprintf(out->runtime_version, sizeof(out->runtime_version), "MSVCRT");
    }
#endif
