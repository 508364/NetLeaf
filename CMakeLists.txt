# NetLeaf - CMake Build Configuration (Pure C)
# NL扩展系统 v3.1.0
# 架构: 核心库 + 独立扩展，运行时自动加载
# 说明: 各扩展模块的目标定义已拆分到 src/<模块>/CMakeLists.txt，
#       本文件仅负责核心库、模块装配（add_subdirectory）以及示例与测试。

cmake_minimum_required(VERSION 3.14)
project(netleaf VERSION 3.1.2 DESCRIPTION "NetLeaf - A Modern High-Performance Network Library" HOMEPAGE_URL "https://github.com/508364/netleaf" LANGUAGES C)

# Allow overriding the C compiler via CC environment variable or cmake -DCMAKE_C_COMPILER=...
# This supports LLVM-MinGW (clang.exe) and GCC/MinGW toolchains.
# 第207轮：MSVC 已移除——Windows 官方支持工具链为 MinGW-w64 / LLVM-MinGW
# （代码含 POSIX 名函数如 strcasecmp，MSVC 无法编译；详见 CHANGELOG）。
if(NOT CMAKE_C_COMPILER)
    if(DEFINED ENV{CC})
        set(CMAKE_C_COMPILER "$ENV{CC}" CACHE STRING "C compiler" FORCE)
    endif()
endif()

set(NETLEAF_VERSION_STRING "${PROJECT_VERSION}-12/31-8c")
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Ubuntu ARM64 的 musl-gcc 默认链接面向 glibc 编译的 libgcc，其中
# lse-init.o 引用 musl 动态库不导出的 __getauxval。关闭 outline atomics
# 可避免拉入该对象；仅在 Linux/ARM64 且宿主 C 库不是 glibc 时启用，
# 不影响 glibc、x86 或常规交叉编译。
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
    include(CheckCSourceCompiles)
    check_c_source_compiles("
      #include <features.h>
      #ifndef __GLIBC__
      #error non-glibc
      #endif
      int main(void) { return 0; }" NETLEAF_HOST_GLIBC)
    if(NOT NETLEAF_HOST_GLIBC
       AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        include(CheckCCompilerFlag)
        check_c_compiler_flag("-mno-outline-atomics" NETLEAF_HAS_NO_OUTLINE_ATOMICS)
        if(NETLEAF_HAS_NO_OUTLINE_ATOMICS)
            add_compile_options(-mno-outline-atomics)
            message(STATUS "NetLeaf: musl/ARM64 detected, disabling outline atomics for libgcc compatibility")
        endif()
    endif()
endif()

# The bundled mbedTLS 2.28 declares cmake_minimum_required(VERSION 2.8.12).
# Raise the effective policy floor to 3.10 so modern CMake neither errors out
# (CMake >= 4.0 rejects < 3.5) nor emits the "< 3.10 will be removed"
# deprecation warning for this vendored subproject.
set(CMAKE_POLICY_VERSION_MINIMUM 3.10 CACHE STRING "CMake policy version floor for legacy subprojects" FORCE)

# ============================================================
# Build Options
# ============================================================

option(BUILD_TESTS "Build test programs" OFF)
option(BUILD_EXAMPLES "Build example programs" OFF)
option(BUILD_MQTT "Build MQTT module" ON)
option(BUILD_MQTT_SERVER "Build MQTT server module" ON)
option(BUILD_TLS "Build TLS2 extension (mbedTLS 2.28, TLS 1.0-1.3)" OFF)
option(BUILD_TLS3 "Build TLS3 extension (mbedTLS 3.x, TLS 1.2/1.3)" ON)
option(BUILD_QUIC "Build QUIC extension (H3 legacy pure logic + self-implemented RFC 9001, requires BUILD_TLS3)" OFF)
option(BUILD_LANG "Build lang extension (official soft dependency)" ON)
# Windows 旧版阻塞式 worker 线程池（已废弃）：默认不编译。
# 默认构建的 Web 服务统一走 IOCP 引擎（本地 + 代理路由）；
# 仅在需要回退/对比测试时显式开启。
option(NETLEAF_LEGACY_WORKER_POOL "Build legacy blocking worker pool (Windows, deprecated)" OFF)

# ============================================================
# BUG-303：Link-Time Optimization (LTO)
# ============================================================
# 默认 OFF（保持向后兼容，避免用户需手动重新生成 build 缓存）。
# 启用后：
#   - GCC/Clang：编译加 -flto，链接加 -flto
# 效果：UDP/HTTP 热路径跨文件内联，实测 5-10% 吞吐提升；
#      代价是编译时间 + 二进制体积增加（对体积敏感可关）。
# 注意：不额外提升优化等级（不追加 -O3 / /O2 /Ob3），沿用 CMake 各
#       build type 的默认优化等级，避免对下游用户产生非预期的等级抬升。
option(NETLEAF_ENABLE_LTO "Enable Link-Time Optimization" OFF)

# ---- Release 优化：-O2 + LTO ----
# 热路径优先：避免 -Os 牺牲吞吐；LTO 跨文件内联抵消部分代码膨胀。
option(NETLEAF_SIZE_OPTIMIZED "Release 使用 -O2 并启用 LTO" ON)
if(NETLEAF_SIZE_OPTIMIZED)
    set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG" CACHE STRING "" FORCE)
    set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG" CACHE STRING "" FORCE)
    set(CMAKE_C_FLAGS_MINSIZEREL "-O2 -DNDEBUG" CACHE STRING "" FORCE)
    message(STATUS "NetLeaf: Release optimization -O2 + LTO")
endif()

# LTO 只作用于 netleaf_core 自身（见 add_library 之后），不下发到第三方
# （mbedTLS/QUIC 等）目标 —— 全局 -flto 会让第三方大文件编译内存暴涨。
if(NETLEAF_ENABLE_LTO OR NETLEAF_SIZE_OPTIMIZED)
    set(NETLEAF_LTO_ENABLED ON)
    message(STATUS "NetLeaf: LTO enabled (-flto, netleaf_core only)")
endif()

# ============================================================
# Sanitizer（竞争/内存检测；二选一，可选）
# ============================================================
# NETLEAF_ENABLE_TSAN=ON：ThreadSanitizer 检查并发竞争；
# NETLEAF_ENABLE_ASAN=ON：AddressSanitizer 检查内存错误。
# 仅用于开发/测试构建，默认 OFF。
option(NETLEAF_ENABLE_TSAN "Build with ThreadSanitizer" OFF)
option(NETLEAF_ENABLE_ASAN "Build with AddressSanitizer" OFF)
if(NETLEAF_ENABLE_TSAN AND NETLEAF_ENABLE_ASAN)
    message(FATAL_ERROR "NETLEAF_ENABLE_TSAN 与 NETLEAF_ENABLE_ASAN 不能同时开启")
endif()
if(NETLEAF_ENABLE_TSAN OR NETLEAF_ENABLE_ASAN)
    if(NETLEAF_ENABLE_TSAN)
        set(NETLEAF_SAN_FLAG "-fsanitize=thread")
    else()
        set(NETLEAF_SAN_FLAG "-fsanitize=address")
    endif()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${NETLEAF_SAN_FLAG} -fno-omit-frame-pointer -g")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${NETLEAF_SAN_FLAG} -fno-omit-frame-pointer -g")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${NETLEAF_SAN_FLAG}")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} ${NETLEAF_SAN_FLAG}")
    message(STATUS "NetLeaf: sanitizer enabled (${NETLEAF_SAN_FLAG})")
endif()

# ============================================================
# Threading
# ============================================================

# POSIX 平台的核心库与部分扩展使用 pthread(互斥量 / pthread_once)。
# 统一在此发现线程库；THREADS_PREFER_PTHREAD_FLAG=ON 使 Threads::Threads
# 以 -pthread 方式提供（既设置编译期特性宏，也完成链接），避免仅 -lpthread
# 时共享库未解析符号导致下游可执行文件链接失败。
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# ============================================================
# Output Directories
# ============================================================

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

if(WIN32)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/lib/debug)
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/lib/debug)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/lib/release)
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/lib/release)
endif()

# ============================================================
# Compiler Flags
# ============================================================

add_compile_options(-Wall -Wextra -Wpedantic)

if(WIN32)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
elseif(APPLE)
    add_compile_options(-mmacosx-version-min=10.15)
elseif(ANDROID)
    # Android (Bionic): reuse the Linux/epoll-style POSIX sources.
    # -D_FORTIFY_SOURCE 需要优化等级，而 Bionic 不保证在 -O0 下提供
    # __builtin_object_size，故此处不加；保留默认的 -Wall -Wextra -Wpedantic。
    # Android 共享库导出符号通过 NDK 的 __visibility 机制（NL_API 宏）完成，
    # 无需 -z,relro,-z,now。
elseif(UNIX AND NOT APPLE)
    add_compile_options(-D_FORTIFY_SOURCE=2)
    add_link_options(-Wl,-z,relro,-z,now)
endif()

# ============================================================
# Platform-Specific Source Files (Core)
# ============================================================

if(WIN32)
    set(NETLEAF_PLATFORM_SOURCES
        src/windows/netleaf_windows.c
        src/windows/nl_px_wait_windows.c
        src/windows/encoding/netleaf_encoding_windows.c
        src/windows/lazy/netleaf_lazy_windows.c
        src/windows/sysinfo/netleaf_sysinfo_windows.c
    )
    if(NETLEAF_LEGACY_WORKER_POOL)
        list(APPEND NETLEAF_PLATFORM_SOURCES src/windows/netleaf_worker_pool_windows.c)
        add_compile_definitions(NETLEAF_LEGACY_WORKER_POOL)
    endif()
    set(NL_OPTIMIZE_HTTP_SOURCES
        src/http/netleaf_http_common.c
        src/http/netleaf_http_shortnames.c
        src/windows/optimize/netleaf_http_windows.c
    )
    set(NL_OPTIMIZE_HTTP_TLS_SOURCES
        src/windows/https/netleaf_http_tls_windows.c
    )
    set(NL_OPTIMIZE_COMMON_SOURCES
        src/windows/optimize/netleaf_optimize_windows.c
        src/windows/optimize/netleaf_websocket_windows.c
    )
elseif(APPLE)
    set(NETLEAF_PLATFORM_SOURCES
        src/macos/netleaf_macos.c
        src/macos/nl_px_wait_macos.c
        src/common/nl_encoding_posix.c
        src/common/nl_encoding_iconv.c
        src/macos/lazy/netleaf_lazy_macos.c
        src/macos/sysinfo/netleaf_sysinfo_macos.c
    )
    set(NL_OPTIMIZE_HTTP_SOURCES
        src/http/netleaf_http_common.c
        src/http/netleaf_http_shortnames.c
        src/macos/optimize/netleaf_http_macos.c
    )
    set(NL_OPTIMIZE_HTTP_TLS_SOURCES
        src/macos/https/netleaf_http_tls_macos.c
    )
    set(NL_OPTIMIZE_COMMON_SOURCES
        src/common/nl_optimize_posix.c
        src/macos/optimize/netleaf_websocket_macos.c
    )
elseif(ANDROID)
    # Android 复用 Linux/epoll 风格的 POSIX 源（Bionic 提供 epoll/poll/socket）。
    # 平台差异后端已从 Linux 源拆出，安卓专属实现集中在 src/android/：
    #   - netleaf_encoding_bionic.c    Bionic iconv 回退（minSdk 21 无 iconv，
    #                                  按 __ANDROID_API__ >= 28 自动启用 Bionic iconv）
    #   - netleaf_sysinfo_version_bionic.c  运行库版本串（Bionic）
    set(NETLEAF_PLATFORM_SOURCES
        src/linux/netleaf_linux.c
        src/linux/nl_px_wait_linux.c
        src/common/nl_encoding_posix.c
        src/android/encoding/netleaf_encoding_bionic.c
        src/linux/lazy/netleaf_lazy_linux.c
        src/linux/sysinfo/netleaf_sysinfo_linux.c
        src/android/sysinfo/netleaf_sysinfo_version_bionic.c
    )
    set(NL_OPTIMIZE_HTTP_SOURCES
        src/http/netleaf_http_common.c
        src/http/netleaf_http_shortnames.c
        src/linux/optimize/netleaf_http_linux.c
    )
    set(NL_OPTIMIZE_HTTP_TLS_SOURCES
        src/linux/https/netleaf_http_tls_linux.c
    )
    set(NL_OPTIMIZE_COMMON_SOURCES
        src/common/nl_optimize_posix.c
        src/linux/optimize/netleaf_websocket_linux.c
    )
elseif(UNIX)
    # Linux 平台差异后端：iconv 转码 + glibc 运行库版本串
    # （安卓专属版本在 src/android/，见上方 ANDROID 分支）
    set(NETLEAF_PLATFORM_SOURCES
        src/linux/netleaf_linux.c
        src/linux/nl_px_wait_linux.c
        src/common/nl_encoding_posix.c
        src/common/nl_encoding_iconv.c
        src/linux/lazy/netleaf_lazy_linux.c
        src/linux/sysinfo/netleaf_sysinfo_linux.c
        src/linux/sysinfo/netleaf_sysinfo_version_libc.c
    )
    set(NL_OPTIMIZE_HTTP_SOURCES
        src/http/netleaf_http_common.c
        src/http/netleaf_http_shortnames.c
        src/linux/optimize/netleaf_http_linux.c
    )
    set(NL_OPTIMIZE_HTTP_TLS_SOURCES
        src/linux/https/netleaf_http_tls_linux.c
    )
    set(NL_OPTIMIZE_COMMON_SOURCES
        src/common/nl_optimize_posix.c
        src/linux/optimize/netleaf_websocket_linux.c
    )
endif()

# ============================================================
# Core Library (netleaf) - Pure Networking, No Built-in Modules
# ============================================================

# HTTP（H1/H2 纯逻辑）已融回核心库：netleaf_http_common.c 与各平台
# netleaf_http_<plat>.c 直接编入 netleaf_core，纯 HTTP API 由核心承载。
# （原 H3 / QUIC 代码已迁出主库，见 src/quic 扩展。）
# TLS/HTTPS 作为"HTTP→TLS 连接的中间层扩展"，其平台专属实现位于 src/<plat>/https/netleaf_http_tls_<plat>.c，
# 由独立 CMake 目标 netleaf_https 编译，安装后注册 HTTPS 相关接口。
# 公共工具层（平台无关）：统一收敛各扩展重复的字符串/哈希/一次性守卫工具，
# 编入核心库并以 NL_API 导出，供所有扩展（链接 netleaf_core）直接调用。
set(NETLEAF_COMMON_SOURCES
    src/common/nl_util.c
    src/common/nl_proxy_core.c
    src/common/nl_px_tunnel.c
    src/common/nl_px_pool.c
    src/common/nl_px_io.c
    src/common/nl_px_h2.c
    src/common/nl_px_local.c
    # TLS/H2 隧道槽位所有权句柄（Linux/macOS 公共实现，供线程间迁移使用）
    src/common/nl_px_tls_owner.c
    src/common/nl_uri.c
    src/common/nl_filesrv.c
    src/common/nl_logsys.c
    # 无锁跨线程队列与固定 owner 线程事件层
    src/common/nl_mpmc_ring.c
    src/common/nl_reactor.c
    $<$<PLATFORM_ID:Windows>:src/common/nl_reactor_win32.c>
    $<$<NOT:$<PLATFORM_ID:Windows>>:src/common/nl_reactor_posix.c>
    # 第205轮 WSS：WS-over-TLS 运行时后端（三平台共用；运行时 dlopen
    # netleaf_tls3/tls2，核心库不直接链接 TLS 扩展以避免循环依赖）
    src/common/nl_ws_tls.c
    # 第206轮去重：WS 升级握手/帧解析/帧构造纯逻辑（三平台
    # netleaf_websocket_<plat>.c 共用；与 websocket 一样无条件编入核心库）
    src/common/nl_ws_frame.c
    # REST 风格路由（路径参数/方法分发/请求上下文/响应辅助，
    # nl_server 与 web 引擎两条路径共用；平台无关）
    src/common/nl_rest.c
    # 访问控制（IP 黑白名单 / Token / HTTP Basic Auth，
    # REST 路由守卫与 nl_server 全局共用；平台无关）
    src/common/nl_access.c
    # 第112轮合并同类项：JSON/TOML 解析与序列化（原三引擎内嵌同构
    # 实现约 2190 行收敛为单份；平台无关，含 pretty 序列化与转义输出）
    src/common/nl_json_toml.c
    # 第112轮合并同类项：模板变量替换 + 错误页三件套（原三引擎与
    # errorpage 扩展各内嵌一份同构实现；平台无关，localtime 差异条件编译）
    src/common/nl_render.c
    # 编码模块公共层：编码探测、中文判断/转换与各响应类型转换包装，
    # 平台文件只保留转码后端/控制台输出/系统默认编码查询
    src/common/nl_encoding_common.c
    # 优化层全平台公共实现：slice 视图与 IoT 配置（三平台同构）
    src/common/nl_optimize_common.c
)

set(NETLEAF_CORE_SOURCES
    src/netleaf_module.c
    ${NETLEAF_PLATFORM_SOURCES}
    ${NETLEAF_COMMON_SOURCES}
    ${NL_OPTIMIZE_COMMON_SOURCES}
    ${NL_OPTIMIZE_HTTP_SOURCES}
)

add_library(netleaf_core SHARED ${NETLEAF_CORE_SOURCES})
set_target_properties(netleaf_core PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    OUTPUT_NAME "netleaf"
)
target_include_directories(netleaf_core PUBLIC include include/optimize src)
target_compile_definitions(netleaf_core PRIVATE NL_EXPORTS)

# 体积/性能：仅核心库启用 LTO（跨文件内联热路径），第三方库保持原样。
if(NETLEAF_LTO_ENABLED)
    set_target_properties(netleaf_core PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
    # -fno-fat-lto-objects 仅 GCC 支持；Clang 会告警 "optimization flag not supported"。
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
        target_compile_options(netleaf_core PRIVATE -fno-fat-lto-objects)
        target_link_options(netleaf_core PRIVATE -fno-fat-lto-objects)
    endif()
endif()

# Platform-specific linking for core
if(WIN32)
    target_link_libraries(netleaf_core PRIVATE ws2_32 winmm mswsock bcrypt iphlpapi)
elseif(APPLE)
    target_link_libraries(netleaf_core PRIVATE Threads::Threads iconv)
elseif(ANDROID)
    # Bionic: dl/dlsym/dlopen 已并入 libc，无独立 -ldl；iconv 同样内置。
    # 仅显式链接 pthread（NDK 实际并入 libc，但保留以维持可移植性）与 log
    # （Bionic 的 __android_log 由 liblog 提供，netleaf 可能调用）。
    target_link_libraries(netleaf_core PRIVATE Threads::Threads log)
elseif(UNIX)
    target_link_libraries(netleaf_core PRIVATE Threads::Threads dl)
endif()

# ============================================================
# Extensions - 各扩展模块的目标定义位于各自的 src/<模块>/CMakeLists.txt
# ============================================================

# 基础扩展（始终参与构建，运行时由宿主按需加载）
# Lang 为官方软依赖：BUILD_LANG=ON 时构建并定义 NL_LANG_ENABLE；OFF 时扩展
# 不链接 lang，netleaf_lang.h 中的声明/宏退化为 no-op，无需改动扩展源码。
if(BUILD_LANG)
    # 全局定义 NL_LANG_ENABLE：门控声明（netleaf_lang.h 第62行起）不再依赖
    # "target 恰好链接了 netleaf_lang"——任何 CMake 构建的 target 都能拿到
    # 完整 API 声明；漏链 lang 的调用方从"宏退化静默 no-op"变为链接期显式报错。
    # 手动 gcc 编译（不走 CMake）仍需自行 -DNL_LANG_ENABLE，见 docs/extension_tutorial.md。
    add_compile_definitions(NL_LANG_ENABLE)
    add_subdirectory(src/lang)
endif()
add_subdirectory(src/ipc)
add_subdirectory(src/linkagg)
add_subdirectory(src/vue)
add_subdirectory(src/autocomplete)
add_subdirectory(src/autoroute)
add_subdirectory(src/errorpage)

# TLS 扩展（可选，含内置 mbedTLS 2.28 集成）
# 注意：mbedTLS 2.28 与 3.x 各自以 add_subdirectory 引入，二者都会创建
# CMake 目标 mbedtls/mbedx509/mbedcrypto，同一构建内不允许两个同名目标，
# 故 BUILD_TLS 与 BUILD_TLS3 在同一构建中互斥（源码层面 tls2/tls3 两库可共存）。
if(BUILD_TLS AND BUILD_TLS3)
    message(WARNING "BUILD_TLS 与 BUILD_TLS3 在同一构建中互斥，已忽略 BUILD_TLS。"
                    "请仅保留其一；若需两库共存，请分别构建。")
    set(BUILD_TLS OFF)
endif()

if(BUILD_TLS)
    add_subdirectory(src/tls)
endif()

# TLS3 扩展（可选，内置 mbedTLS 3.x，支持 TLS 1.2/1.3）
# 当 BUILD_TLS 与 BUILD_TLS3 同时启用时，netleaf_https 优先链接 tls3。
if(BUILD_TLS3)
    add_subdirectory(src/tls3)
endif()

# QUIC 扩展（原 quictls 扩展与主库迁出的 H3/QUIC 纯逻辑合并；
# 自研 RFC 9001 数据包保护层，复用 tls3 引入的 mbedTLS 目标）
if(BUILD_QUIC)
    if(BUILD_TLS3)
        add_subdirectory(src/quic)
    else()
        message(WARNING "BUILD_QUIC=ON 需要 BUILD_TLS3=ON（复用其 mbedTLS 目标），已跳过 quic。")
    endif()
endif()

# HTTPS 扩展库（TLS/HTTPS：HTTP→TLS 连接的中间层）：
# 纯 HTTP API 已由核心库承载，本目标仅编译 netleaf_http_tls_<plat>.c，
# 链接 netleaf_core（获取 nl_http_server_t 等 HTTP 类型）+
# netleaf_tls3/tls2 + mbedtls。
# 该库导出 nl_https_get_extension_info，安装/加载后注册 HTTPS 相关接口
# （nl_http_server_enable_tls / nl_http_client_*），见 src/netleaf_module.c
# 的 g_ext_symbol_patterns 自动发现白名单。
# BUILD_TLS=OFF 时不构建；BUILD_TLS3 时优先链接 tls3，否则链接 tls2。
if(BUILD_TLS OR BUILD_TLS3)
    # ---- HTTPS（TLS）扩展库 ----
    add_library(netleaf_https SHARED
        ${NL_OPTIMIZE_HTTP_TLS_SOURCES}
        src/http/netleaf_https_ext.c
        src/http/netleaf_https_session.c
        # HTTP/WS 协议会话与帧逻辑全部由 core 提供（NL_WS_API/NL_HTTP_INT_API
        # 导出），本扩展只做 tls2/3 传输适配，不再自编 nl_ws_frame.c 副本。
    )
    target_include_directories(netleaf_https PUBLIC
        include
        include/optimize
        src
    )
    target_include_directories(netleaf_https PRIVATE
        src/http
    )
    target_compile_definitions(netleaf_https PRIVATE NL_HTTPS_ENABLE NL_EXPORTS NL_EXTENSION_EXPORTS)
    # 共存时优先 tls3；仅 tls2 时用 tls2。
    if(BUILD_TLS3)
        target_compile_definitions(netleaf_https PRIVATE NL_HTTPS_USE_TLS3)
        target_link_libraries(netleaf_https PRIVATE
            netleaf_core
            netleaf_tls3
            mbedtls
            mbedx509
            mbedcrypto
        )
    else()
        target_link_libraries(netleaf_https PRIVATE
            netleaf_core
            netleaf_tls2
            mbedtls
            mbedx509
            mbedcrypto
        )
    endif()
    if(WIN32)
        target_link_libraries(netleaf_https PRIVATE ws2_32)
    elseif(UNIX)
        # Android: NDK pthread is part of libc; Threads::Threads resolves to
        # no extra flag. Explicit -lpthread breaks Android links.
        target_link_libraries(netleaf_https PRIVATE Threads::Threads)
    endif()
    if(BUILD_LANG)
        target_link_libraries(netleaf_https PRIVATE netleaf_lang)
    endif()
endif()

# MQTT 客户端 / 服务端扩展（可选）
if(BUILD_MQTT OR BUILD_MQTT_SERVER)
    add_subdirectory(src/mqtt)
endif()

# ============================================================
# Install Rules
# ============================================================

# Install core library
install(TARGETS netleaf_core
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)

# Install HTTPS extension library (HTTP→TLS 中间层扩展)
if(BUILD_TLS OR BUILD_TLS3)
    install(TARGETS netleaf_https
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
    )
endif()

# Install core headers (各扩展模块的自有头文件由其各自的 CMakeLists.txt 安装)
# 注：原有一行 `install(DIRECTORY include/netleaf ...)` 但 include/netleaf/
# 目录并不存在，CMake 静默跳过（空操作），已删除。
install(FILES
    include/netleaf.h
    include/netleaf_module.h
    include/nl_util.h
    DESTINATION include
)
# 公共 HTTP / 优化 / WebSocket 头（原无任何 install 规则，安装产物缺头）
install(FILES
    include/optimize/netleaf_http.h
    include/optimize/netleaf_optimize.h
    include/optimize/netleaf_websocket.h
    DESTINATION include
)
# 扩展公共头（原无 install 规则）
install(FILES
    include/netleaf_mqtt_server.h
    include/netleaf_vue_assets.h
    DESTINATION include
)

# ============================================================
# 预构建包元数据：pkg-config 与 CMake package config（v3.1.0）
# 生成到 ${CMAKE_BINARY_DIR}/pkgmeta/，由打包脚本随包分发：
#   netleaf.pc                  -> <包根>/netleaf.pc
#   NetLeafConfig.cmake         -> <包根>/lib/cmake/NetLeaf/
#   NetLeafConfigVersion.cmake  -> <包根>/lib/cmake/NetLeaf/
# 扁平包内用户用法：
#   PKG_CONFIG_PATH=<包根> pkg-config --cflags --libs netleaf
#   CMAKE_PREFIX_PATH=<包根> find_package(NetLeaf REQUIRED)
# ============================================================
set(NETLEAF_PKG_META_DIR "${CMAKE_BINARY_DIR}/pkgmeta")
if(WIN32)
    set(NETLEAF_PC_LIBS_PRIVATE "-lws2_32")
elseif(APPLE)
    set(NETLEAF_PC_LIBS_PRIVATE "-lpthread")
else()
    set(NETLEAF_PC_LIBS_PRIVATE "-lpthread -ldl")
endif()
configure_file("${CMAKE_SOURCE_DIR}/cmake/netleaf.pc.in"
               "${NETLEAF_PKG_META_DIR}/netleaf.pc" @ONLY)
configure_file("${CMAKE_SOURCE_DIR}/cmake/NetLeafConfig.cmake.in"
               "${NETLEAF_PKG_META_DIR}/NetLeafConfig.cmake" @ONLY)
include(CMakePackageConfigHelpers)
write_basic_package_version_file("${NETLEAF_PKG_META_DIR}/NetLeafConfigVersion.cmake"
                                 VERSION ${PROJECT_VERSION}
                                 COMPATIBILITY SameMajorVersion)

# ============================================================
# Examples
# ============================================================

if(BUILD_EXAMPLES)
    # Example: basic server
    add_executable(example_server test/test_simple.c)
    target_link_libraries(example_server PRIVATE netleaf_core)

    # Example: extension loading
    add_executable(example_extension examples/plugin_example/test_extension.c)
    target_link_libraries(example_extension PRIVATE netleaf_core ${CMAKE_DL_LIBS})

    # Example: plugin template (build as shared library)
    add_library(example_plugin_template SHARED examples/plugin_template/plugin.c)
    target_link_libraries(example_plugin_template PRIVATE netleaf_core)
    target_compile_definitions(example_plugin_template PRIVATE NL_PLUGIN_EXPORTS)

    # 注意: examples/extension_showcase 已从主构建解耦（源码保留原地，供独立仓库使用），
    #       主工程不再通过 add_subdirectory 引入其任何 target。
endif()

# ============================================================
# Tests
# ============================================================

# 测试程序注册已拆分至 test/CMakeLists.txt（由 BUILD_TESTS 开关控制）。
# MQTT / MQTT Server 开关（BUILD_MQTT / BUILD_MQTT_SERVER）决定是否构建
# netleaf_mqtt / netleaf_mqtt_server 目标；test/CMakeLists.txt 会据此
# 裁剪 test_modules / test_full / test_all 的链接列表与 test_mqtt_server_loopback。
enable_testing()

if(BUILD_TESTS)
    add_subdirectory(test)
endif()

# ============================================================
# Summary
# ============================================================

message(STATUS "")
message(STATUS "NetLeaf ${NETLEAF_VERSION_STRING} Build Configuration")
message(STATUS "===========================================")
message(STATUS "Core Library:     libnetleaf.dll/.so")
message(STATUS "Extensions:")
message(STATUS "  - libnetleaf_lang.dll/.so        (Language support)")
message(STATUS "  - libnetleaf_ipc.dll/.so         (IPC communication)")
message(STATUS "  - libnetleaf_linkagg.dll/.so     (Link aggregation)")
message(STATUS "  - libnetleaf_autoroute.dll/.so   (Auto route)")
message(STATUS "  - libnetleaf_autocomplete.dll/.so (Auto complete)")
message(STATUS "  - libnetleaf_errorpage.dll/.so   (Error pages)")
message(STATUS "  - libnetleaf_vue.dll/.so         (Vue.js support)")
if(BUILD_TLS)
    message(STATUS "  - libnetleaf_tls2.dll/.so        (TLS/SSL encryption, mbedTLS 2.28)")
endif()
if(BUILD_TLS3)
    message(STATUS "  - libnetleaf_tls3.dll/.so        (TLS 1.2/1.3 encryption, mbedTLS 3.x)")
endif()
if(BUILD_TLS OR BUILD_TLS3)
    message(STATUS "  - libnetleaf_https.dll/.so       (HTTPS/TLS, TLS-gated, extension: registers HTTPS APIs)")
endif()
if(BUILD_MQTT)
    message(STATUS "  - libnetleaf_mqtt.dll/.so        (MQTT v3.1.1/v5.0 client)")
endif()
if(BUILD_MQTT_SERVER)
    message(STATUS "  - libnetleaf_mqtt_server.dll/.so (MQTT v5.0 server)")
endif()
message(STATUS "")
message(STATUS "Architecture: Core + Extensions (runtime loaded)")
message(STATUS "")
