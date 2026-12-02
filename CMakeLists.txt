cmake_minimum_required(VERSION 3.25)

project(atk_cli
    VERSION 0.1.0
    DESCRIPTION "Headless CLI for the ALIENTEK ATK-DL16 logic analyzer (docs/SPEC.md)"
    LANGUAGES CXX
)

# === 基础全局配置 ===
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # 供 clang-tidy 与 IDE 使用

option(ATK_ENABLE_CLANG_TIDY "Build with clang-tidy" ON)
option(ATK_ENABLE_SANITIZERS "Enable ASan/UBSan in Debug builds" ON)
option(ATK_BUILD_TESTS "Build unit tests (tests/)" ON)

# === 1. 自定义构建模式：MaxPerf（O3 + 本机指令集 + LTO） ===
set(CMAKE_CXX_FLAGS_MAXPERF "-O3 -DNDEBUG -march=native" CACHE STRING "MaxPerf C++ flags" FORCE)
set(CMAKE_EXE_LINKER_FLAGS_MAXPERF "" CACHE STRING "MaxPerf linker flags" FORCE)
mark_as_advanced(CMAKE_CXX_FLAGS_MAXPERF CMAKE_EXE_LINKER_FLAGS_MAXPERF)

# Release：开启优化，同时保留有符号整数溢出检查（溢出直接 trap）
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG -fsanitize=signed-integer-overflow -fsanitize-trap=signed-integer-overflow" CACHE STRING "Release C++ flags" FORCE)

# === 2. 隔离的严格编译选项（仅作用于本项目代码） ===
add_library(atk_strict_options INTERFACE)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(atk_strict_options INTERFACE
        -Wall
        -Wextra
        -Wpedantic
        -Werror                 # 所有警告视为错误
        -Wconversion            # 禁止隐式窄化转换
        -Wsign-conversion
        -Wshadow                # 禁止变量遮蔽
        -Wnon-virtual-dtor
        -Wold-style-cast        # 禁止 C 风格强转
        -Wnull-dereference
        -Wdouble-promotion
        -Wformat=2
        -fno-exceptions         # 禁用异常（配合 std::expected）
        -fno-rtti               # 禁用 RTTI
    )

    # Debug 模式下默认开启 ASan + UBSan
    if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND ATK_ENABLE_SANITIZERS)
        target_compile_options(atk_strict_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(atk_strict_options INTERFACE -fsanitize=address,undefined)
    endif()
elseif(MSVC)
    # v1 不支持 Windows（SPEC 第 1 节）；保留选项以便 v2 迁移
    target_compile_options(atk_strict_options INTERFACE
        /W4 /WX /permissive- /GR- /EHs-c- /utf-8
    )
endif()

# === 3. clang-tidy ===
if(ATK_ENABLE_CLANG_TIDY)
    find_program(CLANG_TIDY_EXE NAMES clang-tidy clang-tidy-19)
    if(CLANG_TIDY_EXE)
        set(ATK_CLANG_TIDY_CMD "${CLANG_TIDY_EXE};--config-file=${CMAKE_SOURCE_DIR}/.clang-tidy")
    else()
        message(FATAL_ERROR "ATK_ENABLE_CLANG_TIDY is ON, but clang-tidy was not found.")
    endif()
endif()

# 对本项目目标统一应用：严格选项 + include 根 + clang-tidy + MaxPerf LTO
function(atk_configure_target target)
    target_link_libraries(${target} PRIVATE atk_strict_options)
    target_include_directories(${target} PRIVATE ${PROJECT_SOURCE_DIR}/src)
    if(ATK_CLANG_TIDY_CMD)
        set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${ATK_CLANG_TIDY_CMD}")
    endif()
    if(CMAKE_BUILD_TYPE STREQUAL "MaxPerf")
        include(CheckIPOSupported)
        check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)
        if(ipo_supported)
            set_target_properties(${target} PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
        else()
            message(WARNING "IPO/LTO is not supported: ${ipo_error}")
        endif()
    endif()
endfunction()

# === 4. 业务目标（分层见 docs/SPEC.md 3.1） ===
# [core] 堆分配封印、信号与 fsync 等跨层基础设施
add_library(atk_core STATIC
    src/core/alloc_guard.cpp
    src/core/sys_posix.cpp
)
atk_configure_target(atk_core)
target_include_directories(atk_core PUBLIC ${PROJECT_SOURCE_DIR}/src)

# [L1] 纯内存协议编解码与分块转置（无 libusb / fs / clock 依赖）
add_library(atk_proto STATIC
    src/proto/frame.cpp
    src/proto/frame_parser.cpp
    src/proto/channel_sink.cpp
    src/proto/codec.cpp
    src/proto/transpose.cpp
)
atk_configure_target(atk_proto)
target_include_directories(atk_proto PUBLIC ${PROJECT_SOURCE_DIR}/src)

# [L2] HAL 抽象传输、离线回放与 USB 路径格式化（不依赖 libusb）
add_library(atk_hal STATIC
    src/hal/clock.cpp
    src/hal/replay_transport.cpp
    src/hal/usb_path.cpp
)
atk_configure_target(atk_hal)
target_include_directories(atk_hal PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(atk_hal PUBLIC atk_proto atk_core)

# [L2] libusb-1.0 真机传输（REQ-ARCH-03 唯一外部依赖，系统包动态链接）
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0>=1.0.16)
find_package(Threads REQUIRED)
add_library(atk_hal_usb STATIC
    src/hal/usb_transport.cpp
)
atk_configure_target(atk_hal_usb)
target_include_directories(atk_hal_usb PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(atk_hal_usb PUBLIC atk_hal PRIVATE PkgConfig::LIBUSB Threads::Threads)

# [L6] CLI 参数解析与 JSON 输出工具库
add_library(atk_cli_lib STATIC
    src/cli/parse.cpp
    src/cli/json_writer.cpp
)
atk_configure_target(atk_cli_lib)
target_include_directories(atk_cli_lib PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(atk_cli_lib PRIVATE atk_core)

# [L4] SHA-256、流式分块转置原子落盘与受限 .meta.json 流式读入校验
add_library(atk_storage STATIC
    src/storage/sha256.cpp
    src/storage/capture_writer.cpp
    src/storage/capture_reader.cpp
    src/storage/export_format.cpp
)
atk_configure_target(atk_storage)
target_include_directories(atk_storage PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(atk_storage PUBLIC atk_proto atk_cli_lib atk_core)

# [L5] 离线分析引擎：stats / inspect
add_library(atk_analyze STATIC
    src/analyze/analyze.cpp
)
atk_configure_target(atk_analyze)
target_include_directories(atk_analyze PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(atk_analyze PUBLIC atk_storage atk_proto atk_cli_lib atk_core)

# [L3] Buffer / Stream 采集状态机与内存预算
add_library(atk_capture STATIC
    src/capture/capture.cpp
    src/capture/link.cpp
    src/capture/device_ops.cpp
)
atk_configure_target(atk_capture)
target_include_directories(atk_capture PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(atk_capture PUBLIC atk_hal atk_storage atk_proto atk_cli_lib atk_core)

# [L6] CLI 子命令分发与应用层
add_library(atk_cli_app STATIC
    src/cli/app.cpp
    src/cli/cmd_capture.cpp
    src/cli/cmd_device.cpp
    src/cli/cmd_analyze.cpp
    src/cli/cmd_export.cpp
)
atk_configure_target(atk_cli_app)
target_include_directories(atk_cli_app PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(atk_cli_app PUBLIC atk_analyze atk_capture atk_hal_usb atk_hal atk_storage atk_proto atk_cli_lib atk_core)

# [L6] CLI 可执行文件
add_executable(atk-cli
    src/main.cpp
)
atk_configure_target(atk-cli)
target_link_libraries(atk-cli PRIVATE atk_cli_app atk_core)
target_compile_definitions(atk-cli PRIVATE ATK_CLI_VERSION="${PROJECT_VERSION}")
install(TARGETS atk-cli RUNTIME DESTINATION bin)

# === 5. 测试 ===
if(ATK_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
