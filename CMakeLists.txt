# CMakeList.txt: vgui 的 CMake 项目，在此处包括源代码并定义
# 项目特定的逻辑。
#
cmake_minimum_required(VERSION 3.16)

# 如果支持，请为 MSVC 编译器启用热重载。
if(POLICY CMP0141)
  cmake_policy(SET CMP0141 NEW)
  set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<IF:$<AND:$<C_COMPILER_ID:MSVC>,$<CXX_COMPILER_ID:MSVC>>,$<$<CONFIG:Debug,RelWithDebInfo>:EditAndContinue>,$<$<CONFIG:Debug,RelWithDebInfo>:ProgramDatabase>>")
endif()

project(vgui VERSION 0.3.0 LANGUAGES C CXX)

set(VGUI_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(VGUI_IS_TOP_LEVEL ON)
else()
    set(VGUI_IS_TOP_LEVEL OFF)
endif()

option(VGUI_BUILD_SAMPLES "Build vgui samples and tests" ${VGUI_IS_TOP_LEVEL})
option(VGUI_BUILD_UI_DESIGN "Build UI design delivery tools and runtime even without samples" OFF)
option(VGUI_BUILD_EDITOR_KIT "Build vgui_editor_kit" ON)
option(VGUI_BUILD_CHART "Build the optional vgui_chart module" ON)
option(VGUI_INSTALL "Install vgui headers, libraries and CMake package files" ${VGUI_IS_TOP_LEVEL})
option(VGUI_CORE_ONLY "Build libvgui without the SDL3 backend (engine runtime / headless embedding)" OFF)

# E03: 截图回归测试通过 CTest 注册，CI 可直接运行 ctest -R vgui_screenshots。
if(VGUI_IS_TOP_LEVEL)
    enable_testing()
endif()

if(MSVC)
    add_compile_options(/utf-8)
    add_compile_options(/std:c++latest)
else()
    add_compile_options(-finput-charset=UTF-8)
endif()

IF(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(platform_i)
    set(platform_dir x64)
ELSE()
    set(platform_i 32)
    set(platform_dir x86)
ENDIF()
if(CMAKE_BUILD_TYPE MATCHES "Debug")
    set(platform_dir "${platform_dir}d")
endif()

# 设置 vgui 自身示例/测试的输出目录。作为子目录被引入时不覆盖消费者的
# 输出目录设置。CORE_ONLY 构建单独输出：两种配置的 libvgui.lib 落在同一
# 目录会互相覆盖（后构建的赢），消费者再链接时就会缺后端符号。
if(VGUI_IS_TOP_LEVEL)
    if(VGUI_CORE_ONLY)
        set(VGUI_BIN_SUFFIX "${platform_dir}core")
    else()
        set(VGUI_BIN_SUFFIX "${platform_dir}")
    endif()
    set(EXECUTABLE_OUTPUT_PATH ${PROJECT_SOURCE_DIR}/out/bin/${VGUI_BIN_SUFFIX})
    set(LIBRARY_OUTPUT_PATH ${EXECUTABLE_OUTPUT_PATH})
    LINK_DIRECTORIES(${EXECUTABLE_OUTPUT_PATH})
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# ---- 查找 lib ----
# VGUI_CORE_ONLY 只构建核心（无 SDL3 后端）；采样点 SDL 仅在需要时查找。
if(NOT VGUI_CORE_ONLY)
    find_package(SDL3 REQUIRED)
endif()
find_package(harfbuzz CONFIG REQUIRED)
find_package(Fontconfig REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(glm CONFIG REQUIRED)
if(VGUI_BUILD_EDITOR_KIT OR VGUI_BUILD_SAMPLES OR VGUI_BUILD_CHART OR VGUI_BUILD_UI_DESIGN)
    find_package(nlohmann_json CONFIG REQUIRED)
endif()
if(NOT TARGET PkgConfig::Clipper2)
    pkg_check_modules(Clipper2 REQUIRED IMPORTED_TARGET Clipper2)
endif()
if(NOT TARGET PkgConfig::Clipper2Z)
    pkg_check_modules(Clipper2Z REQUIRED IMPORTED_TARGET Clipper2Z)
endif()

include_directories(${VGUI_SOURCE_DIR}/include)

# 包含子项目。
# 核心构建不编译 ovg 自带的 SDL3 GPU 渲染器，保持整条链无 SDL 依赖。
if(VGUI_CORE_ONLY)
    set(OVG_ENABLE_SDL3_GPURenderer OFF CACHE BOOL "" FORCE)
endif()
add_subdirectory(third_party/ovg)

# OVG 是独立发布的 CMake 包：它自己提供 ovg::ovg 目标、公开 include 目录、
# 安装规则与包配置，vgui 只通过公开接口消费，不再代管它在 vguiTargets 中的
# 导出与头文件安装。完整构建与 core-only 关闭 SDL3 渲染器时源码集合不同，
# 但两者都走 vgui 顶层设置的 LIBRARY_OUTPUT_PATH（按 VGUI_BIN_SUFFIX 分目录），
# 不再需要改写 libovg 的输出目录。保留 vgui::ovg 别名仅供构建树内既有引用
# 使用；安装后消费方应使用 ovg::ovg（vguiConfig 会先 find_dependency(ovg)）。
add_library(vgui::ovg ALIAS libovg)

add_subdirectory(backends)

# 公共头包含 UTF-8 中文注释；把 /utf-8 传给消费者，避免 MSVC 在非 UTF-8
# 代码页下按本地编码解析头文件。C 和 C++ 目标都接受该选项。libovg 的 /utf-8
# 由 ovg 自身以 PUBLIC 传递，vgui 不再代加。
if(MSVC)
    target_compile_options(libvgui INTERFACE /utf-8)
endif()

if(VGUI_BUILD_CHART)
    add_subdirectory(gui/chart)
endif()
if(VGUI_BUILD_EDITOR_KIT)
    add_subdirectory(gui/editor)
endif()
if(VGUI_BUILD_SAMPLES OR VGUI_BUILD_UI_DESIGN)
    add_subdirectory(gui/ui_design)
endif()
if(VGUI_BUILD_SAMPLES)
    add_subdirectory(sample)
endif()

if(VGUI_INSTALL)
    install(TARGETS libvgui
        EXPORT vguiTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

    if(VGUI_BUILD_EDITOR_KIT)
        install(TARGETS vgui_editor_kit
            EXPORT vguiTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()

    if(VGUI_BUILD_CHART)
        install(TARGETS vgui_chart
            EXPORT vguiTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()

    install(FILES include/vgui/vgui.h include/vgui/file_dialog.h include/vgui/richtext.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/vgui)

    # Stage B: SDL3 后端公共头（app_mgr / gui_viewport / 渲染器 / 事件类型）。
    install(DIRECTORY include/vgui/backend
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/vgui)

    # 可选 C++ 便捷头（数据绑定的集合适配器），随核心一起安装。
    install(DIRECTORY include/vgui/binding
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/vgui)

    if(VGUI_BUILD_EDITOR_KIT)
        # 编辑器组件的纯 C 门面（与 vgui.h 同目录），实现在 vgui_editor_kit 中。
        install(FILES include/vgui/vgui_editor.h
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/vgui)
        install(DIRECTORY include/vgui/editor
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/vgui)
    endif()

    if(VGUI_BUILD_CHART)
        install(DIRECTORY include/vgui/chart
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/vgui)
    endif()

    # OVG 公共头与 libovg 由 ovg 自身的安装规则随同一安装前缀装出（ovg::ovg）；
    # vgui 包仅通过 find_dependency(ovg) 把 ovg::ovg 带入消费方构建。
    # 注意 ovg_renderer_sdl3.h 定义了与 vgui vg_fbo_t 冲突的同名结构，
    # 消费方不要在同一翻译单元同时包含它与 vgui 后端公共头。

    # 旧 include 路径的兼容 shim。editor shim 只在 editor kit 实际构建时安装。
    install(FILES include/vgui.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    if(VGUI_BUILD_EDITOR_KIT)
        install(FILES include/vgui_editor_kit.h
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    endif()

    install(FILES LICENSE.txt
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/vgui)

    install(EXPORT vguiTargets
        FILE vguiTargets.cmake
        NAMESPACE vgui::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/vgui)

    configure_package_config_file(
        ${VGUI_SOURCE_DIR}/cmake/vguiConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/vguiConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/vgui)

    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/vguiConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion)

    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/vguiConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/vguiConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/vgui)
endif()
