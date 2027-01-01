# ============================================================
# NetLeaf 测试程序
# ============================================================
# 从顶层 CMakeLists.txt 拆分而来（v2.4.2）。
# 顶层 CMakeLists.txt 在 BUILD_TESTS=ON 时通过 add_subdirectory(test)
# 引入本文件，使测试注册的维护集中在 test/ 目录。
#
# MQTT 开关（BUILD_MQTT / BUILD_MQTT_SERVER）控制 netleaf_mqtt /
# netleaf_mqtt_server 目标是否被构建。本文件通过 generator expression
# 按开关裁剪 test_modules / test_full / test_all 的链接列表，避免
# 未开启 MQTT 时链接 -lnetleaf_mqtt 失败。
#
# 默认 BUILD_MQTT=ON + BUILD_MQTT_SERVER=ON（顶层已设置），因此
# 默认构建下全部测试可正常链接。

# 公共系统库链接（Windows 需要）
if(WIN32)
    set(NL_TEST_SYS_LIBS ws2_32 winmm mswsock bcrypt)
else()
    set(NL_TEST_SYS_LIBS "")
endif()

# MQTT 库链接项（按开关裁剪）
set(NL_TEST_MQTT_LINKS
    $<$<BOOL:${BUILD_MQTT}>:netleaf_mqtt>
    $<$<BOOL:${BUILD_MQTT_SERVER}>:netleaf_mqtt_server>)

# lang 扩展仅在 BUILD_LANG=ON 时存在目标（顶层 CMakeLists.txt:300）。
# 原先 7 处无条件链接 netleaf_lang，-DBUILD_LANG=OFF -DBUILD_TESTS=ON 时
# 链接期直接 cannot find -lnetleaf_lang。
set(NL_TEST_LANG_LINKS $<$<BOOL:${BUILD_LANG}>:netleaf_lang>)

# HTTPS 扩展仅在 BUILD_TLS=ON 或 BUILD_TLS3=ON 时存在目标（顶层 :348）。
# 注意 $<OR:> 只接受 0/1，不接受 ON/OFF，故先在 CMake 侧折算成布尔值。
if(BUILD_TLS OR BUILD_TLS3)
    set(NL_TEST_HAVE_HTTPS 1)
else()
    set(NL_TEST_HAVE_HTTPS 0)
endif()
set(NL_TEST_HTTPS_LINKS $<$<BOOL:${NL_TEST_HAVE_HTTPS}>:netleaf_https>)

# ----------------------------------------------------------------
# 1. test_modules — 全部模块综合测试
# ----------------------------------------------------------------
add_executable(test_modules test_modules.c)
target_link_libraries(test_modules PRIVATE
    netleaf_core ${NL_TEST_LANG_LINKS} netleaf_ipc netleaf_linkagg
    netleaf_autocomplete netleaf_autoroute netleaf_errorpage netleaf_vue
    ${NL_TEST_MQTT_LINKS})
# 与 test_all 同款宏：否则 test_modules/test_full 里的 MQTT 分支永远编译不到，
# 却仍链接 MQTT 库（"覆盖"声明为虚）
target_compile_definitions(test_modules PRIVATE
    $<$<BOOL:${BUILD_MQTT}>:HAVE_NETLEAF_MQTT>
    $<$<BOOL:${BUILD_MQTT_SERVER}>:HAVE_NETLEAF_MQTT_SERVER>)
if(WIN32)
    target_link_libraries(test_modules PRIVATE ${NL_TEST_SYS_LIBS})
endif()
add_test(NAME ModulesTest COMMAND test_modules)

add_executable(test_module_init_atomic test_module_init_atomic.c)
target_link_libraries(test_module_init_atomic PRIVATE netleaf_core)
if(WIN32)
    target_link_libraries(test_module_init_atomic PRIVATE ${NL_TEST_SYS_LIBS})
else()
    target_link_libraries(test_module_init_atomic PRIVATE Threads::Threads)
endif()
target_include_directories(test_module_init_atomic PRIVATE
    ${CMAKE_SOURCE_DIR}/include)
add_test(NAME ModuleInitAtomicTest COMMAND test_module_init_atomic)
set_tests_properties(ModuleInitAtomicTest PROPERTIES TIMEOUT 20)

add_executable(test_global_flags_atomic test_global_flags_atomic.c)
target_link_libraries(test_global_flags_atomic PRIVATE netleaf_core)
if(WIN32)
    target_link_libraries(test_global_flags_atomic PRIVATE ${NL_TEST_SYS_LIBS})
else()
    target_link_libraries(test_global_flags_atomic PRIVATE Threads::Threads)
endif()
target_include_directories(test_global_flags_atomic PRIVATE
    ${CMAKE_SOURCE_DIR}/include)
add_test(NAME GlobalFlagsAtomicTest COMMAND test_global_flags_atomic)
set_tests_properties(GlobalFlagsAtomicTest PROPERTIES TIMEOUT 20)

# ----------------------------------------------------------------
# 2. test_full — 全功能特性测试
# ----------------------------------------------------------------
add_executable(test_full test_full.c)
target_link_libraries(test_full PRIVATE
    netleaf_core ${NL_TEST_LANG_LINKS} netleaf_ipc netleaf_linkagg
    netleaf_autocomplete netleaf_autoroute netleaf_errorpage netleaf_vue
    ${NL_TEST_MQTT_LINKS})
target_compile_definitions(test_full PRIVATE
    $<$<BOOL:${BUILD_MQTT}>:HAVE_NETLEAF_MQTT>
    $<$<BOOL:${BUILD_MQTT_SERVER}>:HAVE_NETLEAF_MQTT_SERVER>)
if(WIN32)
    target_link_libraries(test_full PRIVATE ${NL_TEST_SYS_LIBS})
endif()
add_test(NAME FullTest COMMAND test_full)

# ----------------------------------------------------------------
# 3.1 test_linkagg_pull — 链路聚合反向数据池回归测试（v3.1）
# ----------------------------------------------------------------
add_executable(test_linkagg_pull test_linkagg_pull.c)
target_link_libraries(test_linkagg_pull PRIVATE
    netleaf_core ${NL_TEST_LANG_LINKS} netleaf_ipc netleaf_linkagg)
if(WIN32)
    target_link_libraries(test_linkagg_pull PRIVATE ${NL_TEST_SYS_LIBS})
endif()
add_test(NAME LinkAggPullTest COMMAND test_linkagg_pull)
    # 6h：前端事件化模式回归（NETLEAF_LINKAGG_EVENT=1，同一套断言）
    add_test(NAME LinkAggPullEventTest COMMAND test_linkagg_pull)
    set_tests_properties(LinkAggPullEventTest PROPERTIES
        ENVIRONMENT "NETLEAF_LINKAGG_EVENT=1" TIMEOUT 60)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_linkagg_fallback test_linkagg_pull.c)
    set_target_properties(test_linkagg_fallback PROPERTIES ENABLE_EXPORTS ON)
    target_compile_definitions(test_linkagg_fallback PRIVATE NL_TEST_TIMER_FAILURE)
    target_link_libraries(test_linkagg_fallback PRIVATE
        netleaf_core ${NL_TEST_LANG_LINKS} netleaf_ipc netleaf_linkagg)
    add_test(NAME LinkAggFallbackTest COMMAND test_linkagg_fallback)
    set_tests_properties(LinkAggFallbackTest PROPERTIES
        ENVIRONMENT "NETLEAF_LINKAGG_EVENT=1" TIMEOUT 60 RUN_SERIAL TRUE)
    add_executable(test_linkagg_wait_failure test_linkagg_pull.c)
    set_target_properties(test_linkagg_wait_failure PROPERTIES ENABLE_EXPORTS ON)
    target_compile_definitions(test_linkagg_wait_failure PRIVATE NL_TEST_WAIT_FAILURE)
    target_link_libraries(test_linkagg_wait_failure PRIVATE
        netleaf_core ${NL_TEST_LANG_LINKS} netleaf_ipc netleaf_linkagg)
    add_test(NAME LinkAggWaitFailureTest COMMAND test_linkagg_wait_failure)
    set_tests_properties(LinkAggWaitFailureTest PROPERTIES
        ENVIRONMENT "NETLEAF_LINKAGG_EVENT=1" TIMEOUT 30 RUN_SERIAL TRUE)
endif()

# 6k：池服务宿主连接事件化端到端回归（POSIX；Windows 命名管道保持线程）
if(NOT WIN32)
    add_executable(test_ipc_deadline test_ipc_deadline.c)
    target_link_libraries(test_ipc_deadline PRIVATE netleaf_core ${NL_TEST_LANG_LINKS} netleaf_ipc Threads::Threads)
    add_test(NAME IpcDeadlineTest COMMAND test_ipc_deadline)
    set_tests_properties(IpcDeadlineTest PROPERTIES TIMEOUT 12)

    add_executable(test_linkagg_pool_event test_linkagg_pool_event.c)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set_target_properties(test_linkagg_pool_event PROPERTIES ENABLE_EXPORTS ON)
    endif()
    target_link_libraries(test_linkagg_pool_event PRIVATE
        netleaf_core ${NL_TEST_LANG_LINKS} netleaf_ipc netleaf_linkagg)
    add_test(NAME LinkAggPoolEventTest COMMAND test_linkagg_pool_event)
    set_tests_properties(LinkAggPoolEventTest PROPERTIES TIMEOUT 90)
endif()

# ----------------------------------------------------------------
# 4. test_variable_substitution — 变量替换回归测试（v2.4.0）
# ----------------------------------------------------------------
add_executable(test_variable_substitution test_variable_substitution.c)
target_link_libraries(test_variable_substitution PRIVATE netleaf_core ${NL_TEST_LANG_LINKS})
add_test(NAME VariableSubstitutionTest COMMAND test_variable_substitution)

# ----------------------------------------------------------------
# 4. test_all — 全部模块综合测试（C 源码按 HAVE_NETLEAF_MQTT 裁剪）
# ----------------------------------------------------------------
add_executable(test_all test_all.c)
target_link_libraries(test_all PRIVATE
    netleaf_core ${NL_TEST_LANG_LINKS} netleaf_ipc netleaf_linkagg
    netleaf_autocomplete netleaf_autoroute netleaf_errorpage netleaf_vue
    ${NL_TEST_MQTT_LINKS})
target_compile_definitions(test_all PRIVATE
    $<$<BOOL:${BUILD_MQTT}>:HAVE_NETLEAF_MQTT>
    $<$<BOOL:${BUILD_MQTT_SERVER}>:HAVE_NETLEAF_MQTT_SERVER>)
if(WIN32)
    target_link_libraries(test_all PRIVATE ${NL_TEST_SYS_LIBS})
endif()
add_test(NAME AllModulesTest COMMAND test_all)

# ----------------------------------------------------------------
# 5. test_mqtt_frames — MQTT 帧编码/缓冲区扩容回归测试
#    直接包含 netleaf_mqtt.c 实现，不依赖 netleaf_mqtt 库目标
# ----------------------------------------------------------------
add_executable(test_mqtt_frames test_mqtt_frames.c)
target_link_libraries(test_mqtt_frames PRIVATE netleaf_core ${NL_TEST_LANG_LINKS})
if(WIN32)
    # 该测试直接包含 netleaf_mqtt.c，会用到 winsock 等系统库
    target_link_libraries(test_mqtt_frames PRIVATE ${NL_TEST_SYS_LIBS})
endif()
target_include_directories(test_mqtt_frames PRIVATE ${CMAKE_SOURCE_DIR}/src/mqtt)
target_compile_definitions(test_mqtt_frames PRIVATE NL_MQTT_STATIC)
add_test(NAME MqttFramesTest COMMAND test_mqtt_frames)

# ----------------------------------------------------------------
# 6. test_http_frames — HTTP/2 帧 + QUIC varint 编解码回环测试
#    直接包含 src/http/netleaf_http_common.c，纯内存回环不触网
# ----------------------------------------------------------------
add_executable(test_http_frames test_http_frames.c)
target_link_libraries(test_http_frames PRIVATE netleaf_core)
if(WIN32)
    target_link_libraries(test_http_frames PRIVATE ${NL_TEST_SYS_LIBS})
endif()
target_include_directories(test_http_frames PRIVATE
    ${CMAKE_SOURCE_DIR}/src/http
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/include/optimize)
# 直接包含 netleaf_http_common.c：符号在本可执行文件内定义，
# 定义 NL_HTTP_STATIC 使公共头 NL_API 不标 dllimport，
# 避免 MinGW "redeclared without dllimport attribute" 告警
target_compile_definitions(test_http_frames PRIVATE NL_HTTP_STATIC)
add_test(NAME HttpFramesTest COMMAND test_http_frames)

# ----------------------------------------------------------------
# 6a. test_rest — REST 路由核心逻辑（路径参数/方法分发/405/query/
#     header/通配/HEAD，纯内存回环不触网）
# ----------------------------------------------------------------
add_executable(test_rest test_rest.c)
target_link_libraries(test_rest PRIVATE netleaf_core)
if(WIN32)
    target_link_libraries(test_rest PRIVATE ${NL_TEST_SYS_LIBS})
endif()
target_include_directories(test_rest PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_test(NAME RestTest COMMAND test_rest)

# ----------------------------------------------------------------
# 6a2. test_access — 访问控制核心逻辑（IP 黑白名单/Token/Basic、
#      三层判定顺序、REST 守卫集成，纯内存不触网）
# ----------------------------------------------------------------
add_executable(test_access test_access.c)
target_link_libraries(test_access PRIVATE netleaf_core)
if(WIN32)
    target_link_libraries(test_access PRIVATE ${NL_TEST_SYS_LIBS})
endif()
target_include_directories(test_access PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_test(NAME AccessTest COMMAND test_access)

# ----------------------------------------------------------------
# 6b. test_https_ws — WSS 同端口集成测试（第206轮）
#     HTTPS 与 WSS 共用一个 nlh_tls_server：101 升级、echo、并存、CLOSE
#     证书用 mbedtls 自带 server1 自签（NL_TEST_CERT_DIR 注入源码路径）
#     被测符号全在 netleaf_https 内，故 BUILD_TLS=OFF 且 BUILD_TLS3=OFF
#     时整个目标须跳过（否则链接期 undefined reference）。
# ----------------------------------------------------------------
if(NL_TEST_HAVE_HTTPS)
    add_executable(test_https_ws test_https_ws.c)
    target_link_libraries(test_https_ws PRIVATE ${NL_TEST_HTTPS_LINKS} netleaf_core)
    if(WIN32)
        target_link_libraries(test_https_ws PRIVATE ${NL_TEST_SYS_LIBS})
    endif()
    target_include_directories(test_https_ws PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/include/optimize)
    target_compile_definitions(test_https_ws PRIVATE
        NL_HTTPS_ENABLE
        NL_TEST_CERT_DIR="${CMAKE_SOURCE_DIR}/third-party/mbedtls/tests/data_files")
    add_test(NAME HttpsWsTest COMMAND test_https_ws)

    # TLS 隧道线程间迁移端到端测试（auto 扩容窗口；Windows IOCP 无迁移路径）
    if(NOT WIN32)
        add_executable(test_tls_migration test_tls_migration.c)
        target_link_libraries(test_tls_migration PRIVATE ${NL_TEST_HTTPS_LINKS} netleaf_core)
        target_include_directories(test_tls_migration PRIVATE
            ${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/include/optimize)
        target_compile_definitions(test_tls_migration PRIVATE
            NL_HTTPS_ENABLE
            NL_TEST_CERT_DIR="${CMAKE_SOURCE_DIR}/third-party/mbedtls/tests/data_files")
        add_test(NAME TlsMigrationTest COMMAND test_tls_migration)

        # 6i：TLS 中继事件化端到端回归（NETLEAF_WEB_TLS_EVENT=1，Linux 首发）
        add_executable(test_tls_relay_event test_tls_relay_event.c)
        target_link_libraries(test_tls_relay_event PRIVATE ${NL_TEST_HTTPS_LINKS} netleaf_core)
        target_include_directories(test_tls_relay_event PRIVATE
            ${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/include/optimize)
        target_compile_definitions(test_tls_relay_event PRIVATE
            NL_HTTPS_ENABLE
            NL_TEST_CERT_DIR="${CMAKE_SOURCE_DIR}/third-party/mbedtls/tests/data_files")
        add_test(NAME TlsRelayEventTest COMMAND test_tls_relay_event)
        set_tests_properties(TlsRelayEventTest PROPERTIES TIMEOUT 90)
    endif()
endif()

# ----------------------------------------------------------------
# 7. test_mqtt_server_loopback — MQTT 服务端事件循环/真实下发集成测试
#    回环 socket，需 mqtt + mqtt_server 目标同时开启
# ----------------------------------------------------------------
if(BUILD_MQTT AND BUILD_MQTT_SERVER)
    add_executable(test_mqtt_server_loopback test_mqtt_server_loopback.c)
    target_link_libraries(test_mqtt_server_loopback PRIVATE
        netleaf_core ${NL_TEST_LANG_LINKS} netleaf_mqtt netleaf_mqtt_server)
    if(WIN32)
        target_link_libraries(test_mqtt_server_loopback PRIVATE ${NL_TEST_SYS_LIBS})
    endif()
    target_include_directories(test_mqtt_server_loopback PRIVATE ${CMAKE_SOURCE_DIR}/include)
    if(BUILD_TLS)
        target_compile_definitions(test_mqtt_server_loopback PRIVATE
            NL_TEST_MQTT_TLS=1
            NL_TEST_CERT_DIR="${CMAKE_SOURCE_DIR}/third-party/mbedtls/tests/data_files")
    endif()
    add_test(NAME MqttServerLoopbackTest COMMAND test_mqtt_server_loopback)

    add_executable(test_mqtt_init_atomic test_mqtt_init_atomic.c)
    target_link_libraries(test_mqtt_init_atomic PRIVATE
        netleaf_core ${NL_TEST_LANG_LINKS} netleaf_mqtt netleaf_mqtt_server)
    if(WIN32)
        target_link_libraries(test_mqtt_init_atomic PRIVATE ${NL_TEST_SYS_LIBS})
    else()
        target_link_libraries(test_mqtt_init_atomic PRIVATE Threads::Threads)
    endif()
    target_include_directories(test_mqtt_init_atomic PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME MqttInitAtomicTest COMMAND test_mqtt_init_atomic)
    set_tests_properties(MqttInitAtomicTest PROPERTIES TIMEOUT 15)
endif()

# ----------------------------------------------------------------
# 8. test_quictls — QUIC 扩展（原 quictls + 主库迁出的 H3 纯逻辑）回归测试
#    需 BUILD_QUIC=ON 且 BUILD_TLS3=ON（quic 扩展复用 tls3 的 mbedTLS 目标）。
#    覆盖 KAT / 密钥调度 / 握手+证书 / QUIC+H3 / 可靠性 / 流控 / QPACK。
# ----------------------------------------------------------------
if(BUILD_QUIC AND BUILD_TLS3)
    add_executable(test_quictls test_quictls.c)
    target_link_libraries(test_quictls PRIVATE netleaf_core netleaf_quic)
    if(WIN32)
        target_link_libraries(test_quictls PRIVATE ${NL_TEST_SYS_LIBS})
    endif()
    target_include_directories(test_quictls PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME QuicTlsTest COMMAND test_quictls)

    # 9. h3_server_main — 独立 H3 服务端 harness：供外部 QUIC 客户端（aioquic）连接
    add_executable(h3_server_main quictls_h3_server_main.c)
    target_link_libraries(h3_server_main PRIVATE netleaf_core netleaf_quic)
    if(WIN32)
        target_link_libraries(h3_server_main PRIVATE ${NL_TEST_SYS_LIBS})
    endif()
    target_include_directories(h3_server_main PRIVATE ${CMAKE_SOURCE_DIR}/include)
endif()

# ----------------------------------------------------------------
# 10. test_web_engine — P12 Web 引擎集成测试
#     覆盖 CONTENT/FILE/REDIRECT/PROXY/HEAD/404 + slowloris 空闲回收
#     + 客户端提前断开健壮性；回环 socket，不使用 mock
# ----------------------------------------------------------------
add_executable(test_web_engine test_web_engine.c)
target_link_libraries(test_web_engine PRIVATE netleaf_core ${NL_TEST_LANG_LINKS})
if(WIN32)
    target_link_libraries(test_web_engine PRIVATE ${NL_TEST_SYS_LIBS})
endif()
target_include_directories(test_web_engine PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_test(NAME WebEngineTest COMMAND test_web_engine)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_proxy_first_write test_web_engine.c)
    target_compile_definitions(test_proxy_first_write PRIVATE NL_TEST_FIRST_WRITE)
    set_target_properties(test_proxy_first_write PROPERTIES ENABLE_EXPORTS ON)
    target_link_libraries(test_proxy_first_write PRIVATE netleaf_core ${NL_TEST_LANG_LINKS} Threads::Threads)
    add_test(NAME ProxyFirstWriteTest COMMAND test_proxy_first_write)
    set_tests_properties(ProxyFirstWriteTest PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE)
endif()

# ----------------------------------------------------------------
# 11. test_uri — RFC 3986 URI 端点 + 物理文件隔离回归测试（第192轮）
#     覆盖 percent-decode/encode、dot-segment 规范化、越根拒绝、
#     resolve_file 根目录约束（含符号链接逃逸）、is_under 边界
# ----------------------------------------------------------------
add_executable(test_uri test_uri.c)
target_link_libraries(test_uri PRIVATE netleaf_core)
if(WIN32)
    target_link_libraries(test_uri PRIVATE ${NL_TEST_SYS_LIBS})
endif()
target_include_directories(test_uri PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_test(NAME UriTest COMMAND test_uri)

# ----------------------------------------------------------------
# 12. test_log — 统一日志系统回归测试（第193轮）
#     覆盖级别过滤/回调分发/debug模式/文件sink/大小轮转/close
# ----------------------------------------------------------------
add_executable(test_log test_log.c)
target_link_libraries(test_log PRIVATE netleaf_core)
if(WIN32)
    target_link_libraries(test_log PRIVATE ${NL_TEST_SYS_LIBS})
else()
    find_package(Threads REQUIRED)
    target_link_libraries(test_log PRIVATE Threads::Threads)
endif()
target_include_directories(test_log PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_test(NAME LogSystemTest COMMAND test_log)
set_tests_properties(LogSystemTest PROPERTIES TIMEOUT 30)

# ----------------------------------------------------------------
# 11. bench_web — P8 引擎压测工具（Linux/macOS/Windows 全平台，第189轮跨平台移植）
#     对比 legacy pool / engine 单实例 / engine 多实例 / auto 自动伸缩
# ----------------------------------------------------------------
add_executable(bench_web bench_web.c)
target_link_libraries(bench_web PRIVATE netleaf_core ${NL_TEST_LANG_LINKS})
find_package(Threads REQUIRED)
target_link_libraries(bench_web PRIVATE Threads::Threads)
target_include_directories(bench_web PRIVATE ${CMAKE_SOURCE_DIR}/include)
if(WIN32)
    target_link_libraries(bench_web PRIVATE ${NL_TEST_SYS_LIBS} psapi)
endif()
# 压测工具不注册为 ctest（手动运行）

# ----------------------------------------------------------------
# 12. test_legacy_access_log — Linux legacy/worker 访问日志连接归属
#     同一 keep-alive 连续请求、fd 复用、多 worker 交错三种场景，
#     逐条核对路径、响应长度和客户端源端口，防止连接状态串请求。
# ----------------------------------------------------------------
if(NOT WIN32 AND NOT APPLE)
    add_executable(test_legacy_access_log test_legacy_access_log.c)
    target_link_libraries(test_legacy_access_log PRIVATE
        netleaf_core Threads::Threads)
    target_include_directories(test_legacy_access_log PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME LegacyAccessLogIsolationTest
             COMMAND test_legacy_access_log)
    set_tests_properties(LegacyAccessLogIsolationTest PROPERTIES TIMEOUT 30)
endif()

# ----------------------------------------------------------------
# 13. test_platforms — 扩展平台识别（Android 独立平台 / all 标签）
# ----------------------------------------------------------------
add_executable(test_platforms test_platforms.c)
target_link_libraries(test_platforms PRIVATE netleaf_core)
if(WIN32)
    target_link_libraries(test_platforms PRIVATE ${NL_TEST_SYS_LIBS})
endif()
target_include_directories(test_platforms PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_test(NAME PlatformMetadataTest COMMAND test_platforms)

add_executable(test_lazy_atomic test_lazy_atomic.c)
target_link_libraries(test_lazy_atomic PRIVATE netleaf_core Threads::Threads)
add_test(NAME LazyAtomicTest COMMAND test_lazy_atomic)
set_tests_properties(LazyAtomicTest PROPERTIES TIMEOUT 15)

# ----------------------------------------------------------------
# 14. test_reactor — 无锁队列 / 跨平台事件层回归
# ----------------------------------------------------------------
add_executable(test_reactor test_reactor.c)
target_link_libraries(test_reactor PRIVATE netleaf_core Threads::Threads)
if(WIN32)
    target_link_libraries(test_reactor PRIVATE ${NL_TEST_SYS_LIBS})
endif()
add_test(NAME ReactorRingTest COMMAND test_reactor)
set_tests_properties(ReactorRingTest PROPERTIES TIMEOUT 30)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # 使用 POSIX socket/poll 代替 Winsock 系统调用，实际编译 Windows 后端源码。
    add_executable(test_wsapoll_backend test_wsapoll_backend.c
        ../src/common/nl_reactor.c ../src/common/nl_mpmc_ring.c)
    target_include_directories(test_wsapoll_backend PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/winsock_compat)
    target_link_libraries(test_wsapoll_backend PRIVATE Threads::Threads)
    add_test(NAME WsaPollBackendTest COMMAND test_wsapoll_backend)
    set_tests_properties(WsaPollBackendTest PROPERTIES TIMEOUT 15)
    add_executable(test_win_tls_pump test_win_tls_pump.c)
    add_test(NAME WinTlsPumpTest COMMAND test_win_tls_pump)
    set_tests_properties(WinTlsPumpTest PROPERTIES TIMEOUT 10)
    add_executable(test_iocp_schedule test_iocp_schedule.c)
    target_link_libraries(test_iocp_schedule PRIVATE Threads::Threads)
    add_test(NAME IocpScheduleTest COMMAND test_iocp_schedule)
    set_tests_properties(IocpScheduleTest PROPERTIES TIMEOUT 10)

    # 通过可执行文件符号覆盖扩展查询，直接验证公共层的 TLS 契约探测。
    add_executable(test_tls_contract_cache test_tls_contract_cache.c)
    set_target_properties(test_tls_contract_cache PROPERTIES ENABLE_EXPORTS ON)
    target_link_libraries(test_tls_contract_cache PRIVATE netleaf_core Threads::Threads)
    add_test(NAME TlsContractCacheTest COMMAND test_tls_contract_cache)
    set_tests_properties(TlsContractCacheTest PROPERTIES TIMEOUT 15 RUN_SERIAL TRUE)
    add_executable(test_tls_contract_failure test_tls_contract_cache.c)
    set_target_properties(test_tls_contract_failure PROPERTIES ENABLE_EXPORTS ON)
    target_compile_definitions(test_tls_contract_failure PRIVATE NL_TEST_CONTRACT_FAILURE)
    target_link_libraries(test_tls_contract_failure PRIVATE netleaf_core Threads::Threads)
    add_test(NAME TlsContractFailureTest COMMAND test_tls_contract_failure)
    set_tests_properties(TlsContractFailureTest PROPERTIES TIMEOUT 15 RUN_SERIAL TRUE)
endif()

# ----------------------------------------------------------------
# 15. test_http_event — 事件驱动明文 HTTP/1.1 与 WS 服务端回归
# ----------------------------------------------------------------
if(NOT WIN32)
    add_executable(test_web_bind test_web_bind.c)
    target_link_libraries(test_web_bind PRIVATE netleaf_core Threads::Threads)
    add_test(NAME WebBindTest COMMAND test_web_bind)
    set_tests_properties(WebBindTest PROPERTIES TIMEOUT 20)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(test_web_bind_mac test_web_bind.c)
        target_compile_definitions(test_web_bind_mac PRIVATE NL_TEST_FAKE_MAC)
        set_target_properties(test_web_bind_mac PROPERTIES ENABLE_EXPORTS ON)
        target_link_libraries(test_web_bind_mac PRIVATE netleaf_core Threads::Threads)
        add_test(NAME WebBindMacTest COMMAND test_web_bind_mac)
        set_tests_properties(WebBindMacTest PROPERTIES TIMEOUT 20)
    endif()

    add_executable(test_auto_capacity test_auto_capacity.c)
    target_link_libraries(test_auto_capacity PRIVATE netleaf_core Threads::Threads)
    add_test(NAME AutoCapacityTest COMMAND test_auto_capacity)
    set_tests_properties(AutoCapacityTest PROPERTIES TIMEOUT 15 SKIP_RETURN_CODE 77)

    add_executable(test_h2c_queue test_h2c_queue.c)
    target_link_libraries(test_h2c_queue PRIVATE netleaf_core Threads::Threads)
    add_test(NAME H2cQueueTest COMMAND test_h2c_queue)
    set_tests_properties(H2cQueueTest PROPERTIES TIMEOUT 20)

    add_executable(test_http_event test_http_event.c)
    target_link_libraries(test_http_event PRIVATE netleaf_core Threads::Threads)
    if(TARGET netleaf_https)
        target_link_libraries(test_http_event PRIVATE netleaf_https)
        target_compile_definitions(test_http_event PRIVATE NL_HTTPS_ENABLE)
    endif()
    add_test(NAME HttpEventTest COMMAND test_http_event)
    set_tests_properties(HttpEventTest PROPERTIES TIMEOUT 30)
endif()

# ----------------------------------------------------------------
# 16. test_px_wait — 统一 fd 等待（高 fd 回归，防 FD_SETSIZE 越界）
# ----------------------------------------------------------------
if(NOT WIN32)
    add_executable(test_px_wait test_px_wait.c)
    target_link_libraries(test_px_wait PRIVATE netleaf_core Threads::Threads)
    add_test(NAME PxWaitTest COMMAND test_px_wait)
    set_tests_properties(PxWaitTest PROPERTIES TIMEOUT 30)
endif()

# ----------------------------------------------------------------
# 17. test_pipeline — 单连接 100 管道请求（auto 引擎递归栈溢出回归）
# ----------------------------------------------------------------
if(NOT WIN32)
    add_executable(test_pipeline test_pipeline.c)
    target_link_libraries(test_pipeline PRIVATE netleaf_core Threads::Threads)
    add_test(NAME PipelineTest COMMAND test_pipeline)
    set_tests_properties(PipelineTest PROPERTIES TIMEOUT 30)
endif()

# ----------------------------------------------------------------
# 18. test_sanitizer_smoke — TSan/ASan 冒烟（仅在 sanitizer 构建下注册）
# ----------------------------------------------------------------
if(NOT WIN32 AND (NETLEAF_ENABLE_TSAN OR NETLEAF_ENABLE_ASAN))
    add_executable(test_sanitizer_smoke test_sanitizer_smoke.c)
    target_link_libraries(test_sanitizer_smoke PRIVATE Threads::Threads)
    add_test(NAME SanitizerSmokeTest COMMAND test_sanitizer_smoke)
    set_tests_properties(SanitizerSmokeTest PROPERTIES
        TIMEOUT 30
        SKIP_RETURN_CODE 66
        SKIP_REGULAR_EXPRESSION "unexpected memory mapping"
        FAIL_REGULAR_EXPRESSION "WARNING: ThreadSanitizer;ERROR: AddressSanitizer")
endif()

# ----------------------------------------------------------------
# 19. test_lifecycle_stress — 服务端反复启停生命周期回归（第165轮）
#     覆盖 core HTTP / legacy server / Web 引擎 / LinkAgg 多轮启停，
#     固化“反复启停验证”，防止 running 原子化/停止路径回归。
# ----------------------------------------------------------------
if(NOT WIN32)
    add_executable(test_lifecycle_stress test_lifecycle_stress.c)
    target_link_libraries(test_lifecycle_stress PRIVATE
        netleaf_core netleaf_ipc netleaf_linkagg Threads::Threads)
    target_include_directories(test_lifecycle_stress PRIVATE
        ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME LifecycleStressTest COMMAND test_lifecycle_stress)
    set_tests_properties(LifecycleStressTest PROPERTIES TIMEOUT 60)
endif()
