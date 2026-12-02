cmake_minimum_required(VERSION 3.25)

project(vulcan_cpp_project
    VERSION 0.1.0
    LANGUAGES CXX
)

# === 基础全局配置 ===
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # 供 clang-tidy 与 IDE 使用

option(VULCAN_ENABLE_CLANG_TIDY "Build with clang-tidy" ON)
option(VULCAN_ENABLE_SANITIZERS "Enable ASan/UBSan in Debug builds" ON)

# === 1. 定义自定义构建模式：MaxPerf ===
# 对标 Vulcan 的 maxperf profile（极致优化 + 本机指令集 + 链接时优化）
set(CMAKE_CXX_FLAGS_MAXPERF "-O3 -DNDEBUG -march=native" CACHE STRING "MaxPerf C++ flags" FORCE)
set(CMAKE_EXE_LINKER_FLAGS_MAXPERF "" CACHE STRING "MaxPerf linker flags" FORCE)
mark_as_advanced(CMAKE_CXX_FLAGS_MAXPERF CMAKE_EXE_LINKER_FLAGS_MAXPERF)

# Release 模式：开启优化，同时保留有符号整数溢出检查（溢出直接 trap 崩溃，对标 Vulcan）
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG -fsanitize=signed-integer-overflow -fsanitize-trap=signed-integer-overflow" CACHE STRING "Release C++ flags" FORCE)

# === 2. 隔离的严格编译选项（仅作用于本项目代码） ===
add_library(vulcan_strict_options INTERFACE)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(vulcan_strict_options INTERFACE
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
    if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND VULCAN_ENABLE_SANITIZERS)
        target_compile_options(vulcan_strict_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(vulcan_strict_options INTERFACE -fsanitize=address,undefined)
    endif()
elseif(MSVC)
    target_compile_options(vulcan_strict_options INTERFACE
        /W4 /WX /permissive- /GR- /EHs-c-
    )
endif()

# === 3. 集成 clang-tidy ===
if(VULCAN_ENABLE_CLANG_TIDY)
    find_program(CLANG_TIDY_EXE NAMES clang-tidy)
    if(CLANG_TIDY_EXE)
        set(VULCAN_CLANG_TIDY_CMD "${CLANG_TIDY_EXE};--config-file=${CMAKE_SOURCE_DIR}/.clang-tidy")
    else()
        message(FATAL_ERROR "VULCAN_ENABLE_CLANG_TIDY is ON, but clang-tidy was not found.")
    endif()
endif()

# === 4. 业务可执行文件（示例） ===
add_executable(app
    src/main.cpp
)

target_link_libraries(app PRIVATE vulcan_strict_options)

# 仅对业务目标启用 clang-tidy
if(VULCAN_CLANG_TIDY_CMD)
    set_target_properties(app PROPERTIES CXX_CLANG_TIDY "${VULCAN_CLANG_TIDY_CMD}")
endif()

# MaxPerf 模式下开启 IPO / LTO（对标 fat LTO）
if(CMAKE_BUILD_TYPE STREQUAL "MaxPerf")
    include(CheckIPOSupported)
    check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)
    if(ipo_supported)
        set_target_properties(app PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
    else()
        message(WARNING "IPO/LTO is not supported: ${ipo_error}")
    endif()
endif()
