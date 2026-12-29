# NetLeaf Android 构建指南

NetLeaf v3.1.1 支持 Android（Bionic，**API 28+**）交叉编译。复用 Linux/epoll 风格的
POSIX 源，CMake 通过 `elseif(ANDROID)` 分支自动切换编译选项、源文件列表与核心库链接。

> **范围说明**：Android 覆盖**核心库 + 全部扩展**。一键脚本构建整个工程，产出
> `netleaf_core` 与各扩展共享库（`lang`/`ipc`/`linkagg`/`vue`/`autocomplete`/
> `autoroute`/`errorpage`/`tls3`/`https`/`mqtt`/`mqtt_server`）。扩展在运行时由
> 扩展系统自动发现并加载（见下文「扩展库放置位置」）。

> **minSdk 28 的原因**：Bionic 自 API 28 起提供 `iconv_open`/`iconv`/`iconv_close`，
> API 28+ 下编码转换（UTF-8/GBK/Big5 等）可用；21–27 仍可编译，但转码后端回退为
> "不转换、原样输出"。

## 支持矩阵

| 项 | 取值 |
|---|---|
| 目标 ABI | `arm64-v8a`（aarch64，推荐）、`armeabi-v7a`（32 位 ARM）、`x86_64`（模拟器） |
| minSdkVersion | 28（Android 9，推荐）；21 仍可编译但无编码转换 |
| 编译器 | NDK clang（r25+，自带 CMake toolchain；已实测 r30 / Clang 21） |
| STL | 未显式设置（纯 C 项目，NDK 默认 c++_static，不引入 STL 运行时） |
| NEON | 默认开启（`ANDROID_ARM_NEON=ON`） |
| 产物 | `libnetleaf.so`（核心库）+ `libnetleaf_<扩展>.so`（全部扩展）+ 公共头文件 |

## 前置条件

1. **Android NDK**（r25+）。安装方式：
   ```bat
   :: 通过 sdkmanager（需要已安装 Android SDK command-line tools）
   sdkmanager "ndk;27.2.12479018"
   ```
   或手动下载解压，记住其目录路径。

2. **CMake**（3.20+，建议 4.x）。
3. **构建工具**：`ninja`（首选）或 `nmake` / `make`。
4. **Java**（仅 sdkmanager 安装 NDK 时需要）。

## 一键构建

### Windows

```bat
build_android.bat            :: 构建全部三 ABI
build_android.bat aarch64    :: 仅 arm64-v8a
build_android.bat armeabi-v7a
build_android.bat x86_64
```

脚本会自动探测 NDK 路径（优先级：环境变量 `ANDROID_NDK` / `ANDROID_NDK_HOME` /
`ANDROID_NDK_ROOT` / `NDK_HOME` / `NDK_ROOT` → `<ANDROID_HOME>\ndk` /
`<ANDROID_SDK_ROOT>\ndk` → `%LOCALAPPDATA%\Android\Sdk\ndk` 等常见安装位置；
若指向 SDK 根目录则自动选版本号最大的 `ndk\<版本>` 子目录）。产物写入
`build-android\<abi>\stage-lib\`。

### Linux / macOS（含 WSL）

```bash
./build_android.sh          # 构建全部三 ABI
./build_android.sh aarch64  # 仅 aarch64
```

脚本按 `ANDROID_NDK` / `ANDROID_NDK_HOME` / `ANDROID_NDK_ROOT` / `NDK_HOME` /
`NDK_ROOT` 环境变量探测，其次 `<ANDROID_HOME>/ndk`、`<ANDROID_SDK_ROOT>/ndk`、
`$HOME/Android/Sdk/ndk`、`$HOME/Library/Android/sdk/ndk` 等候选路径，
并自动选取版本号最大的 NDK 子目录。

## 手动 CMake（不依赖脚本）

```bash
# 示例：仅编 arm64-v8a
mkdir -p build-android/arm64-v8a && cd build-android/arm64-v8a
cmake -G "Ninja" -S ../../.. -B . \
      -DCMAKE_TOOLCHAIN_FILE="<NDK>/build/cmake/android.toolchain.cmake" \
      -DCMAKE_BUILD_TYPE=Release \
      -DANDROID_ABI=arm64-v8a \
      -DANDROID_PLATFORM=android-28 \
      -DANDROID_STL=c++_shared \
      -DANDROID_ARM_NEON=ON \
      -DBUILD_TESTS=OFF -DBUILD_EXAMPLES=OFF \
      -DBUILD_TLS=OFF -DBUILD_TLS3=ON -DBUILD_MQTT=OFF -DBUILD_MQTT_SERVER=OFF \
      -DBUILD_LANG=ON -DBUILD_LINKAGG=ON -DBUILD_VUE=OFF -DBUILD_AUTOCOMPLETE=ON \
      -DBUILD_AUTOROUTE=OFF -DBUILD_ERRORPAGE=ON -DBUILD_IPC=ON -DBUILD_HTTPS=OFF
ninja
```

## 在 Android Studio 工程中集成

把 `stage-lib` 下的内容复制到 Android 工程的 `jniLibs/` 与 `cpp/`：

```
app/
├─ src/main/
│  ├─ jniLibs/arm64-v8a/                  # 核心 + 全部扩展，同一目录
│  │  ├─ libnetleaf.so
│  │  ├─ libnetleaf_lang.so
│  │  ├─ libnetleaf_tls3.so
│  │  └─ ...                               # 其余 libnetleaf_*.so
│  ├─ jniLibs/armeabi-v7a/                # 同上
│  ├─ jniLibs/x86_64/                     # 同上
│  └─ cpp/
│     └─ include/                         # 公共头文件（来自 stage-lib，含 optimize/）
```

在工程 CMakeLists 中按 `ANDROID_ABI` 预导入对应的 `libnetleaf.so` 并链接
（`add_library(netleaf SHARED IMPORTED)` + `set_target_properties(... IMPORTED_LOCATION ...)`）。

## 扩展库放置位置（重要）

Android 应用的原生库位于**应用私有目录**（`Context.getApplicationInfo().nativeLibraryDir`，
安装时由系统从 `jniLibs/<abi>/` 解包）。NetLeaf 的扩展系统在 `nl_modules_init()` 时按以下
顺序查找扩展库：

1. **核心库所在目录**（Android 默认，推荐）：即 `nativeLibraryDir`。把全部
   `libnetleaf_*.so` 与 `libnetleaf.so` 一起放进 `jniLibs/<abi>/`，系统会自动把它们解包到
   同一私有目录，扩展系统通过 `dladdr` 取得 `libnetleaf.so` 的路径后扫描该目录。
   **无需任何额外配置**，也不依赖当前工作目录（Android 应用的 cwd 通常是 `/`，旧的
   `./extensions` 约定在设备上永远找不到）。
2. **调用方显式指定**：`nl_extension_set_auto_load_dir(path)`，`path` 应为应用私有目录
   下的绝对路径（如 `getFilesDir()` 或 `nativeLibraryDir`）。不要使用公共存储或硬编码
   `/data/local/tmp`。
3. **回退**：上述均未找到扩展时，沿用桌面约定的 `./extensions`。

**权限说明**：应用私有目录由系统管理，`dlopen` 同一 APK 内的库无需额外权限。把扩展库
放到 `/sdcard` 等公共位置会因 SELinux 与动态加载器限制而失败。

扩展元数据通过 `platforms` 字符串声明支持的平台。Android 是独立平台（不等同于 Linux）：

- `"Windows,Linux,MacOS,Android"` —— 明确声明支持 Android；
- `"all"` —— **包含 Android 在内的全部平台**；
- 仅写 `"Linux"` 的旧扩展**不会**在 Android 上被识别为可用（`nl_extension_supports_platform(id, "android")` 返回 0）。

官方扩展（lang/ipc/linkagg/vue/autocomplete/autoroute/errorpage/mqtt/mqtt_server/tls3/https）
均已声明 Android 支持。

## Bionic 兼容性说明

Android 的 Bionic libc 与 glibc 差异通过**平台后端拆分**处理（`src` 树已无
`__ANDROID__` 编译分支）：

- **转码后端**：接口定义在 `src/common/netleaf_encoding_backend.h`
  （`nl_encoding_backend_open/convert/default_codeset`）：
  - Linux/macOS（glibc/musl/Apple iconv）：`src/common/nl_encoding_iconv.c`
    （iconv_open/iconv/nl_langinfo）；
  - Android：`src/android/encoding/netleaf_encoding_bionic.c` —— `__ANDROID_API__ >= 28` 时启用
    Bionic iconv（iconv_open/iconv/iconv_close 自 API 28 起可用），21–27 回退为
    不转码（open 返回 NULL、codeset 返回 NULL，上层自动回退原文本）。
  - Linux/macOS/Android 共用的 POSIX 编码实现是 `src/common/nl_encoding_posix.c`，
    只调用后端接口，不包含 iconv/langinfo 平台分支；纯逻辑在
    `src/common/nl_encoding_common.c`。
- **运行库版本串**：`src/common/netleaf_sysinfo_version.h` +
  `src/linux/sysinfo/netleaf_sysinfo_version_libc.c`（glibc 版本号）/
  `src/android/sysinfo/netleaf_sysinfo_version_bionic.c`（"Bionic (NDK)"），
  `netleaf_sysinfo_linux.c` 中原 `__ANDROID__` 分支已移除。
- **随机数**：`netleaf_http_linux.c` 保留无条件 `#include <sys/random.h>`
  （NDK r25+ 提供该头文件，实测 NDK r30 编译通过）；主库已无 `getrandom()` 调用
  （v3.0.0 起 QUIC/H3 拆分至独立 `quic` 扩展，连接 ID 生成改用 mbedTLS CTR_DRBG；
  该扩展已于 2026-11-21 停止支持，不再更新）。
- 核心库链接：`dl`/`iconv` 在 Bionic 已并入 libc，`ANDROID` 分支仅显式链
  `Threads::Threads` 与 `log`（Bionic `__android_log` 由 liblog 提供）。
- `epoll_create1`（API 21+）/`flock`/`/proc/cpuinfo` 均受 Bionic 支持。

各扩展 CMakeLists 中 `if(UNIX)` 链接 `Threads::Threads`、`elseif(UNIX)` 指向
Linux 源文件，Android 会自动命中，无需单独改动。

扩展系统运行时：`nl_modules_init()` 在 Android 上默认扫描**核心库所在目录**
（`nativeLibraryDir`，应用私有）自动发现 `libnetleaf_*.so`；详见上文
「扩展库放置位置」。`__ANDROID__` 下 Android 作为独立平台参与
`nl_module_is_platform_supported()` 判定。

## 验证

一键脚本构建整个工程，成功后 `build-android/<abi>/stage-lib/` 应包含：

```
libnetleaf.so                  # 核心库
libnetleaf_lang.so             # 多语言
libnetleaf_ipc.so              # 进程间通信
libnetleaf_linkagg.so          # 链路聚合
libnetleaf_vue.so              # Vue 支持
libnetleaf_autocomplete.so     # 自动补全
libnetleaf_autoroute.so        # 智能路由
libnetleaf_errorpage.so        # 错误页
libnetleaf_tls3.so             # TLS 1.2/1.3
libnetleaf_https.so            # HTTPS
libnetleaf_mqtt.so             # MQTT 客户端
libnetleaf_mqtt_server.so      # MQTT 服务端
*.h                            # 全部公共头（含 optimize/ 子目录）
```

历史实测记录（2026-11-13，minSdk 21）：NDK 30.0.16248370（r30，Clang 21）、
`ANDROID_PLATFORM=android-21`，arm64-v8a / armeabi-v7a / x86_64 三 ABI 核心库构建通过。

用 NDK 的 `llvm-readelf` 检查产物架构与导出符号：

```bash
<NDK>/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf \
  -d build-android/arm64-v8a/lib/libnetleaf.so | grep -E "SONAME|NEEDED"
```
