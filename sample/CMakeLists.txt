find_package(EnTT CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(zlib CONFIG REQUIRED)

# With validation enabled, matching pixels must not hide invalid SPIR-V.
set(VGUI_SPIRV_VALIDATION_ERROR "Validation Error: .*VUID-VkShaderModuleCreateInfo-pCode-087(37|40)")
option(VGUI_TEST_OVG_FENCE_VALIDATION "Register OVG fence checks that require the Vulkan validation layer" OFF)

# vgui C API 控件演示（独立目标，不影响原示例）
set(SRC_DEMO
    vgui_demo.cpp
)

# 多窗口宿主示例（两个独立 OS 窗口各挂一个 vgui_context / Dock）
set(SRC_MULTIWINDOW_DEMO
    vgui_multiwindow_demo.cpp
)

# Dock 面板拖出/合并示例（浮动面板 → 真 OS 窗口，目标 B 第一步的库化组件）
set(SRC_DOCK_FLOATER_DEMO
    vgui_dock_floater_demo.cpp
)

# 跨窗口 Dock 投放目标解析示例（目标 C 第一步：注册表 + 命中测试）
set(SRC_CROSSWINDOW_DOCK_DEMO
    vgui_crosswindow_dock_demo.cpp
)

# 编辑框行为自测（无需窗口/GPU，直接跑逻辑）
set(SRC_EDIT_TEST
    vgui_edit_test.cpp
)

# R0 运行时嵌入自测：无窗口/无 GPU/无 SDL，验证核心嵌入最小循环
set(SRC_RUNTIME_EMBED_TEST
    vgui_runtime_embed_test.cpp
)

# R1 HUD 合成示例：3D 场景 + HUD，load-op / 离屏纹理两种合成模式
set(SRC_RUNTIME_HUD
    vgui_runtime_hud.cpp
    phase0_renderer.cpp
)

# R3-2 运行时基准（无窗口离屏渲染，分段计时）
set(SRC_RUNTIME_BENCH
    vgui_runtime_bench.cpp
)

# 列表/树/菜单模型自测（无需窗口/GPU，直接跑逻辑）
set(SRC_MODEL_TEST
    vgui_model_test.cpp
)

# vgui_editor_kit MVP 骨架自测（无需窗口/GPU）
set(SRC_EDITOR_KIT_TEST
    vgui_editor_kit_test.cpp
)

# 游戏编辑器 dogfood 示例（editor_shell + M3 Outliner 全流程）
set(SRC_GAME_EDITOR
    vgui_game_editor.cpp
    phase0_renderer.cpp
)

# 电子表格 demo：S0+S1 扩展 table_view 的多列排序 / 矩形选区 / TSV 剪贴板。
# 需要真实 GPU 窗口；用 VGUI_SPREADSHEET_SIM=1 跑有界自检，失败返回 1。
set(SRC_SPREADSHEET_DEMO
    vgui_spreadsheet_demo.cpp
)

# Phase 0: 3D FBO -> native texture -> VGUI_IMAGE
set(SRC_PHASE0
    vgui_phase0.cpp
    phase0_renderer.cpp
)

# OVG 原生纹理离屏读回测试（方向/裁剪/tint/flip/九宫格/旋转/矩阵/clip/update/fini）
set(SRC_OVG_TEXTURE_TEST
    ovg_texture_test.cpp
)

# OVG tools.hpp 常用图形离屏像素断言测试（基础形状/渐变/虚线/符号/编辑器组件/取色器）
set(SRC_OVG_TOOLS_TEST
    ovg_tools_test.cpp
)

# A08 OVGS 图片节点资源解析/上传缓存测试（mock ovg_ctx_cb，无需 GPU）
set(SRC_OVG_SCENE_JSON_TEST
    ovg_scene_json_test.cpp
)

# vgui 原生纹理离屏读回测试（create/crop/tint/flip/update/release）
set(SRC_VGUI_TEXTURE_TEST
    vgui_texture_test.cpp
)

# vgui_render_target 离屏目标测试（raw vector / context -> texture -> image）
set(SRC_RENDER_TARGET_TEST
    vgui_render_target_test.cpp
)

# vgui 后端特效管线（vg_effect_t）离屏像素回归：mask -> blur -> 合成
set(SRC_FX_TEST
    vgui_fx_test.cpp
)

# E03 截图回归测试：离屏渲染编辑器关键状态，与基线 PNG 容差对比
set(SRC_SCREENSHOT_TEST
    vgui_screenshot_test.cpp
)

# C API 头文件/链接冒烟测试（以 C 编译）
set(SRC_C_API_TEST
    vgui_c_api_test.c
)

# sample 需要的私有头文件（内部 pch/editor 头、SDL3 backend 头、OVG 头）。
# 这些路径不会出现在安装后的 vgui 公共接口中。
add_library(vgui_sample_common INTERFACE)
target_include_directories(vgui_sample_common INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${VGUI_SOURCE_DIR}/gui
    ${VGUI_SOURCE_DIR}/backends)
# OVG 头路径由 libovg 的 PUBLIC 接口传递，不再直引用子模块源码目录。
target_link_libraries(vgui_sample_common INTERFACE libovg)

# ---- 公共头文件自包含检查 ----
# 每个安装的公共头单独生成一个翻译单元，只通过公共 include 目录解析依赖。
# 这样既检查头文件自包含，也保证它们不依赖 gui/、backends/ 或 OVG 私有头。
set(VGUI_PUBLIC_HEADERS
    "${VGUI_SOURCE_DIR}/include/vgui/vgui.h"
    "${VGUI_SOURCE_DIR}/include/vgui/file_dialog.h"
    "${VGUI_SOURCE_DIR}/include/vgui/richtext.h"
    "${VGUI_SOURCE_DIR}/include/vgui.h")
# Optional C++ binding helpers are pure core (no SDL), checked even in CORE_ONLY.
file(GLOB VGUI_PUBLIC_BINDING_HEADERS CONFIGURE_DEPENDS
    "${VGUI_SOURCE_DIR}/include/vgui/binding/*.h")
list(APPEND VGUI_PUBLIC_HEADERS ${VGUI_PUBLIC_BINDING_HEADERS})
file(GLOB VGUI_PUBLIC_BACKEND_HEADERS CONFIGURE_DEPENDS
    "${VGUI_SOURCE_DIR}/include/vgui/backend/*.h")
# CORE_ONLY 构建没有 SDL3，后端公共头无法编译，只检查核心/kit/chart 头。
if(NOT VGUI_CORE_ONLY)
    list(APPEND VGUI_PUBLIC_HEADERS ${VGUI_PUBLIC_BACKEND_HEADERS})
endif()
if(VGUI_BUILD_EDITOR_KIT)
    file(GLOB VGUI_PUBLIC_EDITOR_HEADERS CONFIGURE_DEPENDS
        "${VGUI_SOURCE_DIR}/include/vgui/editor/*.h")
    list(APPEND VGUI_PUBLIC_HEADERS
        ${VGUI_PUBLIC_EDITOR_HEADERS}
        "${VGUI_SOURCE_DIR}/include/vgui/vgui_editor.h"
        "${VGUI_SOURCE_DIR}/include/vgui_editor_kit.h")
endif()
if(VGUI_BUILD_CHART)
    file(GLOB VGUI_PUBLIC_CHART_HEADERS CONFIGURE_DEPENDS
        "${VGUI_SOURCE_DIR}/include/vgui/chart/*.h")
    list(APPEND VGUI_PUBLIC_HEADERS ${VGUI_PUBLIC_CHART_HEADERS})
endif()

set(VGUI_HEADER_TEST_SOURCES)
foreach(header IN LISTS VGUI_PUBLIC_HEADERS)
    file(RELATIVE_PATH header_rel "${VGUI_SOURCE_DIR}/include" "${header}")
    string(REPLACE "\\" "/" header_rel "${header_rel}")
    string(MAKE_C_IDENTIFIER "${header_rel}" header_id)
    set(header_src "${CMAKE_CURRENT_BINARY_DIR}/header_self_containment/${header_id}.cpp")
    file(WRITE "${header_src}" "#include <${header_rel}>\n")
    list(APPEND VGUI_HEADER_TEST_SOURCES "${header_src}")
endforeach()

add_library(vgui_headers_test OBJECT ${VGUI_HEADER_TEST_SOURCES})
if(VGUI_BUILD_EDITOR_KIT)
    target_link_libraries(vgui_headers_test PRIVATE vgui::editor_kit)
else()
    target_link_libraries(vgui_headers_test PRIVATE vgui::vgui)
endif()

# ---- 可执行文件 ----
# SDL 依赖目标（demo/phase0/离屏渲染类测试）只在完整构建中编译；
# CORE_ONLY 构建保留全部 headless 测试与运行时嵌入测试。

if(NOT VGUI_CORE_ONLY)
add_executable(vgui_demo ${SRC_DEMO})
target_link_libraries(vgui_demo PRIVATE vgui_sample_common vgui::vgui EnTT::EnTT ZLIB::ZLIB)
if(VGUI_BUILD_EDITOR_KIT)
    # 代码编辑器卡片直接复用 editor kit 的 code_editor；未构建 kit 时
    # 该卡片整体被编译宏裁掉，demo 仍是纯 C API 示例。
    target_link_libraries(vgui_demo PRIVATE vgui::editor_kit)
    target_compile_definitions(vgui_demo PRIVATE VGUI_DEMO_HAS_EDITOR_KIT=1)
endif()

add_executable(vgui_richtext_demo vgui_richtext_demo.cpp)
target_link_libraries(vgui_richtext_demo PRIVATE vgui_sample_common vgui::vgui SDL3::SDL3)
target_compile_definitions(vgui_richtext_demo PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")

# Standalone JSON runtime sample (no editor kit); smoke tests need no GPU.
find_path(VGUI_JSON_DEMO_STB_INCLUDE_DIR NAMES stb_image.h PATH_SUFFIXES stb)
if(NOT VGUI_JSON_DEMO_STB_INCLUDE_DIR)
    message(FATAL_ERROR "vgui_ui_json_demo needs stb_image.h (stb)")
endif()
add_executable(vgui_ui_json_demo vgui_ui_json_demo.cpp)
target_link_libraries(vgui_ui_json_demo PRIVATE vgui_sample_common vgui::ui_design_runtime vgui::ui_design_export SDL3::SDL3)
target_include_directories(vgui_ui_json_demo SYSTEM PRIVATE ${VGUI_JSON_DEMO_STB_INCLUDE_DIR})
target_compile_definitions(vgui_ui_json_demo PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME ui_json_demo COMMAND vgui_ui_json_demo --smoke-test)
add_test(NAME ui_json_demo_package COMMAND vgui_ui_json_demo --smoke-test-package)

# 双窗口验证：每个窗口独立的 vgui_context / FBO / rvg，一帧统一提交。
# 需要真实 GPU 窗口，因此不注册到 ctest（CI 未必有显示设备）；用
# VGUI_MW_FRAMES=90 跑有界自检，GPU/窗口创建失败时返回 77。
add_executable(vgui_multiwindow_demo ${SRC_MULTIWINDOW_DEMO})
target_link_libraries(vgui_multiwindow_demo PRIVATE vgui_sample_common vgui::vgui
    SDL3::SDL3 EnTT::EnTT ZLIB::ZLIB)

# Dock 面板拖出/合并：需要真实 GPU 窗口，不注册 ctest；用
# VGUI_FLOATER_SIM=1 跑有界自检（拖出 → 占位 → 合并 → 回复），失败返回 1。
add_executable(vgui_dock_floater_demo ${SRC_DOCK_FLOATER_DEMO})
target_link_libraries(vgui_dock_floater_demo PRIVATE vgui_sample_common
    vgui::vgui SDL3::SDL3 EnTT::EnTT ZLIB::ZLIB)

# 跨窗口 Dock 命中测试：需要真实 GPU 窗口，不注册 ctest；用
# VGUI_XDOCK_SIM=1 跑有界自检（窗口/区/标签命中 + prune/unregister），失败返回 1。
add_executable(vgui_crosswindow_dock_demo ${SRC_CROSSWINDOW_DOCK_DEMO})
target_link_libraries(vgui_crosswindow_dock_demo PRIVATE vgui_sample_common
    vgui::vgui SDL3::SDL3 EnTT::EnTT ZLIB::ZLIB)
endif()

add_executable(vgui_model_test ${SRC_MODEL_TEST})
target_link_libraries(vgui_model_test PRIVATE vgui_sample_common vgui::vgui EnTT::EnTT ZLIB::ZLIB)
target_compile_definitions(vgui_model_test PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
if(VGUI_CORE_ONLY)
    target_compile_definitions(vgui_model_test PRIVATE VGUI_CORE_ONLY)
endif()
add_test(NAME vgui_model COMMAND vgui_model_test)

# U0: document model tests run without a VGUI context or a rendering backend.
add_executable(ui_design_model_test ui_design_model_test.cpp)
target_link_libraries(ui_design_model_test PRIVATE ui_design_model)
add_test(NAME ui_design_model COMMAND ui_design_model_test)

# U1: real VGUI layout/input, without a window, renderer or editor kit.
add_executable(ui_design_runtime_test ui_design_runtime_test.cpp)
target_link_libraries(ui_design_runtime_test PRIVATE ui_design_runtime)
add_test(NAME ui_design_runtime COMMAND ui_design_runtime_test)
add_test(NAME ui_design_runtime_links COMMAND ui_design_runtime_test --links)
set_tests_properties(ui_design_runtime_links PROPERTIES SKIP_RETURN_CODE 77)

# U3: verify/relocate a package and mount it as an independent core consumer.
add_executable(ui_design_delivery_test ui_design_delivery_test.cpp)
target_link_libraries(ui_design_delivery_test PRIVATE vgui::ui_design_export vgui::ui_design_runtime)
add_test(NAME ui_design_delivery COMMAND ui_design_delivery_test)

# R0 运行时嵌入测试：core-only 与完整构建都编译（不触碰 SDL）。
add_executable(vgui_runtime_embed_test ${SRC_RUNTIME_EMBED_TEST})
target_link_libraries(vgui_runtime_embed_test PRIVATE vgui_sample_common vgui::vgui)
target_compile_definitions(vgui_runtime_embed_test PRIVATE
    VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")

# R3-2 运行时基准（无窗口离屏渲染，分段计时；依赖 SDL3 后端，仅完整构建）
if(NOT VGUI_CORE_ONLY)
add_executable(vgui_runtime_bench ${SRC_RUNTIME_BENCH})
target_link_libraries(vgui_runtime_bench PRIVATE vgui_sample_common vgui::vgui)
target_compile_definitions(vgui_runtime_bench PRIVATE
    VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
endif()

if(NOT VGUI_CORE_ONLY)
add_executable(vgui_edit_test ${SRC_EDIT_TEST})
target_link_libraries(vgui_edit_test PRIVATE vgui_sample_common vgui::vgui EnTT::EnTT ZLIB::ZLIB)
endif()

if(VGUI_BUILD_EDITOR_KIT)
add_executable(vgui_editor_kit_test ${SRC_EDITOR_KIT_TEST})
target_link_libraries(vgui_editor_kit_test PRIVATE vgui_sample_common vgui::editor_kit EnTT::EnTT ZLIB::ZLIB)

# 编辑器组件纯 C 门面（vgui_editor.h）以 C 编译并链接 vgui::editor_kit。
add_executable(vgui_editor_c_api_test
    vgui_editor_c_api_test.c
    vgui_editor_c_api_test_views.c
    vgui_editor_c_api_test_data.c
    vgui_editor_c_api_test_shell.c)
target_link_libraries(vgui_editor_c_api_test PRIVATE
    vgui_sample_common vgui::editor_kit EnTT::EnTT ZLIB::ZLIB)
set_target_properties(vgui_editor_c_api_test PROPERTIES LINKER_LANGUAGE CXX)
add_test(NAME vgui_editor_c_api COMMAND vgui_editor_c_api_test)

set(designer_zh_catalog "${CMAKE_CURRENT_SOURCE_DIR}/res/ui-designer/zh-CN.json")
set(designer_en_catalog "${CMAKE_CURRENT_SOURCE_DIR}/res/ui-designer/en-US.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${designer_zh_catalog}" "${designer_en_catalog}")
file(READ "${designer_zh_catalog}" VGUI_DESIGNER_ZH_JSON)
file(READ "${designer_en_catalog}" VGUI_DESIGNER_EN_JSON)
configure_file(ui_designer_catalogs.h.in ui_designer_catalogs.h @ONLY)
set_property(SOURCE ui_designer_locale.cpp APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_BINARY_DIR}/ui_designer_catalogs.h")
add_library(ui_designer_locale STATIC ui_designer_locale.cpp)
target_include_directories(ui_designer_locale PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(ui_designer_locale PRIVATE nlohmann_json::nlohmann_json)
target_compile_features(ui_designer_locale PUBLIC cxx_std_20)
add_executable(ui_designer_locale_persistence_test ui_designer_locale_persistence_test.cpp)
target_link_libraries(ui_designer_locale_persistence_test PRIVATE ui_designer_locale)
add_test(NAME ui_designer_locale_persistence COMMAND ui_designer_locale_persistence_test)

# Embed the palette's small RGBA tiles so the workbench needs neither a system
# emoji font nor an image decoder (including the core-only workbench test).
set(designer_control_icons "${CMAKE_CURRENT_SOURCE_DIR}/res/ui-designer/control-icons/control-palette.rgba")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${designer_control_icons}")
file(READ "${designer_control_icons}" designer_control_rgba HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," designer_control_rgba "${designer_control_rgba}")
string(REPEAT "." 80 designer_icon_row)
string(REGEX REPLACE "(${designer_icon_row})" "\\1\n" designer_control_rgba "${designer_control_rgba}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/ui_designer_control_rgba.inc" CONTENT "${designer_control_rgba}\n")
set_property(SOURCE ui_designer_workbench.cpp APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_BINARY_DIR}/ui_designer_control_rgba.inc")

add_executable(ui_designer_workbench_test ui_designer_workbench_test.cpp ui_designer_workbench.cpp)
target_include_directories(ui_designer_workbench_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(ui_designer_workbench_test PRIVATE ui_design_model vgui::editor_kit ui_designer_locale)
target_compile_definitions(ui_designer_workbench_test PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME ui_designer_workbench COMMAND ui_designer_workbench_test)

if(NOT VGUI_CORE_ONLY)
find_path(VGUI_DESIGNER_STB_INCLUDE_DIR NAMES stb_image.h PATH_SUFFIXES stb)
if(NOT VGUI_DESIGNER_STB_INCLUDE_DIR)
    message(FATAL_ERROR "vgui_ui_designer needs stb_image.h (stb)")
endif()
add_executable(vgui_ui_designer vgui_ui_designer.cpp ui_designer_workbench.cpp ui_designer_preview.cpp ui_designer_options.cpp
    ui_designer_gradient_timeline.cpp)
target_link_libraries(vgui_ui_designer PRIVATE vgui_sample_common vgui::ui_design_export ui_design_runtime vgui::editor_kit SDL3::SDL3 ui_designer_locale)
target_include_directories(vgui_ui_designer PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_include_directories(vgui_ui_designer SYSTEM PRIVATE ${VGUI_DESIGNER_STB_INCLUDE_DIR})
target_compile_definitions(vgui_ui_designer PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME ui_designer_animation_preview COMMAND vgui_ui_designer --smoke-animation-preview)
add_test(NAME ui_designer_gradient_keyframes COMMAND vgui_ui_designer --smoke-gradient-keyframes)
add_test(NAME ui_designer_native COMMAND vgui_ui_designer --smoke-test)
# The full native suite now exercises multiple visible GPU previews and docking gestures.
set_tests_properties(ui_designer_native PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
add_test(NAME ui_designer_game_data COMMAND vgui_ui_designer --smoke-game-data)
add_test(NAME ui_designer_navigation COMMAND vgui_ui_designer --smoke-navigation)
add_test(NAME ui_designer_modal_return COMMAND vgui_ui_designer --smoke-modal-return)
set_tests_properties(ui_designer_game_data ui_designer_navigation ui_designer_modal_return PROPERTIES
    RUN_SERIAL TRUE SKIP_RETURN_CODE 77 TIMEOUT 40)
if(WIN32)
    # SDL's Windows window class and Explorer both use the first EXE icon group.
    set(designer_app_icon_dir "${CMAKE_CURRENT_SOURCE_DIR}/res/ui-designer/app-icon")
    set(designer_app_icon_rc "${designer_app_icon_dir}/vgui_ui_designer.rc")
    target_sources(vgui_ui_designer PRIVATE "${designer_app_icon_rc}")
    set_property(SOURCE "${designer_app_icon_rc}" APPEND PROPERTY OBJECT_DEPENDS
        "${designer_app_icon_dir}/vgui_ui_designer.ico")
    target_sources(vgui_ui_designer PRIVATE ui_designer_native_dialog_exit_smoke.cpp)
    add_test(NAME ui_designer_native_open_exit COMMAND vgui_ui_designer --smoke-native-open-exit)
    add_test(NAME ui_designer_native_save_exit COMMAND vgui_ui_designer --smoke-native-save-exit)
    set_tests_properties(ui_designer_native_open_exit ui_designer_native_save_exit PROPERTIES
        RUN_SERIAL TRUE SKIP_RETURN_CODE 77 TIMEOUT 40)
endif()

add_executable(vgui_game_editor ${SRC_GAME_EDITOR})
target_link_libraries(vgui_game_editor PRIVATE vgui_sample_common vgui::editor_kit EnTT::EnTT ZLIB::ZLIB)

# 电子表格 demo（真实 GPU 窗口，不注册 ctest）；VGUI_SPREADSHEET_SIM=1 自检。
add_executable(vgui_spreadsheet_demo ${SRC_SPREADSHEET_DEMO})
target_link_libraries(vgui_spreadsheet_demo PRIVATE vgui_sample_common
    vgui::editor_kit SDL3::SDL3 EnTT::EnTT ZLIB::ZLIB)
endif()
endif()

if(NOT VGUI_CORE_ONLY)
add_executable(vgui_phase0 ${SRC_PHASE0})
target_link_libraries(vgui_phase0 PRIVATE vgui_sample_common vgui::vgui EnTT::EnTT ZLIB::ZLIB)

add_executable(vgui_runtime_hud ${SRC_RUNTIME_HUD})
target_link_libraries(vgui_runtime_hud PRIVATE vgui_sample_common vgui::vgui
    vgui::ui_design_runtime vgui::ui_design_export EnTT::EnTT ZLIB::ZLIB)
target_include_directories(vgui_runtime_hud SYSTEM PRIVATE ${VGUI_JSON_DEMO_STB_INCLUDE_DIR})
target_compile_definitions(vgui_runtime_hud PRIVATE
    VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME runtime_hud_design COMMAND vgui_runtime_hud --check-design)

add_executable(ovg_texture_test ${SRC_OVG_TEXTURE_TEST})
target_link_libraries(ovg_texture_test PRIVATE vgui_sample_common libovg SDL3::SDL3 glm::glm-header-only)

add_executable(ovg_tools_test ${SRC_OVG_TOOLS_TEST})
target_link_libraries(ovg_tools_test PRIVATE vgui_sample_common libovg SDL3::SDL3 glm::glm-header-only)
target_compile_definitions(ovg_tools_test PRIVATE
    VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
endif()

add_executable(ovg_lifetime_test ovg_lifetime_test.cpp)
target_link_libraries(ovg_lifetime_test PRIVATE vgui_sample_common libovg)
add_test(NAME ovg_canvas_lifetime COMMAND ovg_lifetime_test)
add_test(NAME ovg_empty_recording COMMAND ovg_lifetime_test --recording)
if(NOT VGUI_CORE_ONLY AND OVG_ENABLE_SDL3_GPURenderer)
    target_link_libraries(ovg_lifetime_test PRIVATE SDL3::SDL3)
    add_test(NAME ovg_sdl3_lifetime COMMAND ovg_lifetime_test --gpu)
    set_tests_properties(ovg_sdl3_lifetime PROPERTIES
        SKIP_RETURN_CODE 77 FAIL_REGULAR_EXPRESSION "${VGUI_SPIRV_VALIDATION_ERROR}")
else()
    target_compile_definitions(ovg_lifetime_test PRIVATE VGUI_CORE_ONLY)
endif()

add_executable(ovg_text_rgba_test ovg_text_rgba_test.cpp)
target_link_libraries(ovg_text_rgba_test PRIVATE vgui_sample_common libovg)
target_compile_definitions(ovg_text_rgba_test PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME ovg_text_rgba COMMAND ovg_text_rgba_test)

add_executable(ovg_font_test ovg_font_test.cpp)
target_link_libraries(ovg_font_test PRIVATE vgui_sample_common libovg)
target_compile_definitions(ovg_font_test PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME ovg_font_style COMMAND ovg_font_test)
if(MSVC)
    add_test(NAME ovg_font_heap_lifetime COMMAND ovg_font_test --leak-check)
    set_tests_properties(ovg_font_heap_lifetime PROPERTIES SKIP_RETURN_CODE 77)
endif()

add_executable(ovg_atlas_writes_test ovg_atlas_writes_test.cpp)
target_link_libraries(ovg_atlas_writes_test PRIVATE vgui_sample_common libovg)
target_compile_definitions(ovg_atlas_writes_test PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME ovg_atlas_writes COMMAND ovg_atlas_writes_test)

add_executable(vgui_richtext_test vgui_richtext_test.cpp)
target_link_libraries(vgui_richtext_test PRIVATE vgui_sample_common vgui::vgui libovg)
target_compile_definitions(vgui_richtext_test PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME vgui_richtext COMMAND vgui_richtext_test)

add_executable(ovg_text_glow_test ovg_text_glow_test.cpp)
target_link_libraries(ovg_text_glow_test PRIVATE vgui_sample_common libovg)
target_compile_definitions(ovg_text_glow_test PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME ovg_text_glow COMMAND ovg_text_glow_test)
if(NOT VGUI_CORE_ONLY AND OVG_ENABLE_SDL3_GPURenderer)
    target_link_libraries(ovg_text_glow_test PRIVATE SDL3::SDL3)
    add_test(NAME ovg_text_glow_gpu COMMAND ovg_text_glow_test --gpu)
    set_tests_properties(ovg_text_glow_gpu PROPERTIES
        SKIP_RETURN_CODE 77 FAIL_REGULAR_EXPRESSION "${VGUI_SPIRV_VALIDATION_ERROR}")
    foreach(backend IN ITEMS ovg vgui)
        add_executable(${backend}_color_glyph_test ovg_color_glyph_test.cpp)
        target_link_libraries(${backend}_color_glyph_test PRIVATE vgui_sample_common libovg SDL3::SDL3)
        target_compile_definitions(${backend}_color_glyph_test PRIVATE VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
        add_test(NAME ${backend}_color_glyph_gpu COMMAND ${backend}_color_glyph_test)
        set_tests_properties(${backend}_color_glyph_gpu PROPERTIES
            SKIP_RETURN_CODE 77 FAIL_REGULAR_EXPRESSION "${VGUI_SPIRV_VALIDATION_ERROR}")
        add_executable(${backend}_sdl3_effect_blend_test sdl3_effect_blend_test.cpp)
        target_link_libraries(${backend}_sdl3_effect_blend_test PRIVATE vgui_sample_common libovg SDL3::SDL3)
        if(backend STREQUAL "vgui")
            target_link_libraries(${backend}_color_glyph_test PRIVATE vgui::vgui)
            target_compile_definitions(${backend}_color_glyph_test PRIVATE TEST_VGUI_SDL3)
            target_link_libraries(${backend}_sdl3_effect_blend_test PRIVATE vgui::vgui)
            target_compile_definitions(${backend}_sdl3_effect_blend_test PRIVATE TEST_VGUI_SDL3)
        endif()
        add_test(NAME ${backend}_sdl3_effect_blend COMMAND ${backend}_sdl3_effect_blend_test)
        set_tests_properties(${backend}_sdl3_effect_blend PROPERTIES SKIP_RETURN_CODE 77)
    endforeach()
    # O2.2 validates finalized commands with real, differently formatted attachments.
    # No GPU submission/readback; inability to create the attachments is a failure.
    add_executable(ovg_colr_vector_test ovg_colr_vector_test.cpp)
    target_link_libraries(ovg_colr_vector_test PRIVATE
        vgui_sample_common vgui::vgui libovg SDL3::SDL3 glm::glm-header-only)
    target_compile_definitions(ovg_colr_vector_test PRIVATE
        OVG_COLR_FIXTURE_DIR="${VGUI_SOURCE_DIR}/third_party/ovg/sample/res/ovg-colr-fixture")
    add_test(NAME ovg_colr_vector_commands COMMAND ovg_colr_vector_test)
    set_property(TEST ovg_colr_vector_commands PROPERTY FAIL_REGULAR_EXPRESSION "${VGUI_SPIRV_VALIDATION_ERROR}")
    foreach(backend IN ITEMS ovg vgui)
        add_executable(${backend}_colr_sdl3_scope_test ovg_colr_sdl3_scope_test.cpp)
        target_link_libraries(${backend}_colr_sdl3_scope_test PRIVATE
            vgui_sample_common libovg SDL3::SDL3 glm::glm-header-only)
        target_compile_definitions(${backend}_colr_sdl3_scope_test PRIVATE
            OVG_COLR_FIXTURE_DIR="${VGUI_SOURCE_DIR}/third_party/ovg/sample/res/ovg-colr-fixture")
        if(backend STREQUAL "vgui")
            target_link_libraries(${backend}_colr_sdl3_scope_test PRIVATE vgui::vgui)
            target_compile_definitions(${backend}_colr_sdl3_scope_test PRIVATE TEST_VGUI_SDL3)
        endif()
        add_test(NAME ${backend}_colr_sdl3_scope_test COMMAND ${backend}_colr_sdl3_scope_test)
        add_executable(${backend}_colr_vector_gpu_test ovg_colr_vector_gpu_test.cpp)
        target_link_libraries(${backend}_colr_vector_gpu_test PRIVATE vgui_sample_common libovg SDL3::SDL3)
        target_compile_definitions(${backend}_colr_vector_gpu_test PRIVATE
            OVG_COLR_FIXTURE_DIR="${VGUI_SOURCE_DIR}/third_party/ovg/sample/res/ovg-colr-fixture")
        if(backend STREQUAL "vgui")
            target_link_libraries(${backend}_colr_vector_gpu_test PRIVATE vgui::vgui)
            target_compile_definitions(${backend}_colr_vector_gpu_test PRIVATE TEST_VGUI_SDL3)
        endif()
        # This is a native acceptance check, not a smoke test that can skip.
        add_test(NAME ${backend}_colr_vector_gpu COMMAND ${backend}_colr_vector_gpu_test)

        add_executable(${backend}_text_gradient_gpu_test ovg_text_gradient_gpu_test.cpp)
        target_link_libraries(${backend}_text_gradient_gpu_test PRIVATE vgui_sample_common libovg SDL3::SDL3)
        target_compile_definitions(${backend}_text_gradient_gpu_test PRIVATE
            OVG_TEXT_GRADIENT_FONT_DIR="${VGUI_SOURCE_DIR}/sample/res/fonts"
            OVG_COLR_FIXTURE_DIR="${VGUI_SOURCE_DIR}/third_party/ovg/sample/res/ovg-colr-fixture")
        if(backend STREQUAL "vgui")
            target_link_libraries(${backend}_text_gradient_gpu_test PRIVATE vgui::vgui)
            target_compile_definitions(${backend}_text_gradient_gpu_test PRIVATE TEST_VGUI_SDL3)
        endif()
        add_test(NAME ${backend}_text_gradient_gpu COMMAND ${backend}_text_gradient_gpu_test)
        set_property(TEST ${backend}_colr_sdl3_scope_test ${backend}_colr_vector_gpu ${backend}_text_gradient_gpu
            PROPERTY FAIL_REGULAR_EXPRESSION "${VGUI_SPIRV_VALIDATION_ERROR}")
        if(backend STREQUAL "ovg")
            set_property(TEST ovg_colr_sdl3_scope_test ovg_text_gradient_gpu APPEND PROPERTY
                FAIL_REGULAR_EXPRESSION "Validation Error: .*VUID-vkResetFences-pFences-01123")
            if(VGUI_TEST_OVG_FENCE_VALIDATION)
                foreach(target IN ITEMS ovg_colr_sdl3_scope_test ovg_text_gradient_gpu_test)
                    add_test(NAME ${target}_vulkan_validation COMMAND "${CMAKE_COMMAND}"
                        "-Dtest_exe=$<TARGET_FILE:${target}>" -P "${CMAKE_CURRENT_SOURCE_DIR}/run_vulkan_validation.cmake")
                endforeach()
            endif()
        endif()

        # Native production-atlas benchmark; not run by CTest.
        add_executable(${backend}_gradient_card_atlas_bench gradient_card_atlas_bench.cpp)
        target_link_libraries(${backend}_gradient_card_atlas_bench PRIVATE vgui_sample_common libovg SDL3::SDL3)
        target_compile_definitions(${backend}_gradient_card_atlas_bench PRIVATE
            VGUI_GRADIENT_CARD_FONT="${VGUI_SOURCE_DIR}/sample/res/fonts/DejaVuSans.ttf")
        if(backend STREQUAL "vgui")
            target_link_libraries(${backend}_gradient_card_atlas_bench PRIVATE vgui::vgui)
            target_compile_definitions(${backend}_gradient_card_atlas_bench PRIVATE TEST_VGUI_SDL3)
        endif()
    endforeach()
    # Native O3.2 performance baseline; intentionally not run by CTest.
    add_executable(vgui_text_gradient_bench vgui_text_gradient_bench.cpp)
    target_link_libraries(vgui_text_gradient_bench PRIVATE vgui_sample_common vgui::vgui libovg SDL3::SDL3)
    target_compile_definitions(vgui_text_gradient_bench PRIVATE
        VGUI_GRADIENT_CARD_FONT="${VGUI_SOURCE_DIR}/sample/res/fonts/DejaVuSans.ttf"
        VGUI_TEXT_GRADIENT_BENCH_FONT="${VGUI_SOURCE_DIR}/sample/res/fonts/ovg-color-glyph-fixture/OvgColorGlyphFixture.ttf")
else()
    target_compile_definitions(ovg_text_glow_test PRIVATE VGUI_CORE_ONLY)
endif()

add_executable(ovg_scene_json_test ${SRC_OVG_SCENE_JSON_TEST})
target_link_libraries(ovg_scene_json_test PRIVATE vgui_sample_common libovg nlohmann_json::nlohmann_json)

if(NOT VGUI_CORE_ONLY)
add_executable(vgui_texture_test ${SRC_VGUI_TEXTURE_TEST})
target_link_libraries(vgui_texture_test PRIVATE vgui_sample_common vgui::vgui libovg SDL3::SDL3 glm::glm-header-only)

add_executable(vgui_render_target_test ${SRC_RENDER_TARGET_TEST})
target_link_libraries(vgui_render_target_test PRIVATE vgui_sample_common vgui::vgui libovg SDL3::SDL3 glm::glm-header-only)
add_test(NAME vgui_render_target COMMAND vgui_render_target_test)
set_tests_properties(vgui_render_target PROPERTIES SKIP_RETURN_CODE 77)

add_executable(vgui_checked_upload_test vgui_checked_upload_test.cpp)
target_link_libraries(vgui_checked_upload_test PRIVATE vgui_sample_common vgui::vgui libovg SDL3::SDL3 glm::glm-header-only)
add_test(NAME vgui_checked_upload COMMAND vgui_checked_upload_test)
set_tests_properties(vgui_checked_upload PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)

add_executable(vgui_fx_test ${SRC_FX_TEST})
target_link_libraries(vgui_fx_test PRIVATE vgui_sample_common vgui::vgui libovg SDL3::SDL3 glm::glm-header-only)
target_compile_definitions(vgui_fx_test PRIVATE
    VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME vgui_fx COMMAND vgui_fx_test)
set_tests_properties(vgui_fx PROPERTIES SKIP_RETURN_CODE 77)
set_property(TEST vgui_render_target vgui_fx PROPERTY FAIL_REGULAR_EXPRESSION "${VGUI_SPIRV_VALIDATION_ERROR}")
endif()

if(VGUI_BUILD_EDITOR_KIT AND NOT VGUI_CORE_ONLY)
add_executable(vgui_screenshot_test ${SRC_SCREENSHOT_TEST})
target_link_libraries(vgui_screenshot_test PRIVATE vgui_sample_common vgui::editor_kit libovg
    SDL3::SDL3 EnTT::EnTT ZLIB::ZLIB glm::glm-header-only)
target_compile_definitions(vgui_screenshot_test PRIVATE
    VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
add_test(NAME vgui_screenshots
    COMMAND vgui_screenshot_test
        --baseline-dir "${VGUI_SOURCE_DIR}/sample/screenshots"
        --out-dir "${CMAKE_BINARY_DIR}/screenshots")
set_tests_properties(vgui_screenshots PROPERTIES
    SKIP_RETURN_CODE 77 FAIL_REGULAR_EXPRESSION "${VGUI_SPIRV_VALIDATION_ERROR}")
endif()

add_executable(vgui_c_api_test ${SRC_C_API_TEST})
target_link_libraries(vgui_c_api_test PRIVATE vgui_sample_common vgui::vgui EnTT::EnTT ZLIB::ZLIB)
set_target_properties(vgui_c_api_test PROPERTIES LINKER_LANGUAGE CXX)

if(VGUI_BUILD_CHART)
    add_executable(vgui_chart_test vgui_chart_test.c)
    target_link_libraries(vgui_chart_test PRIVATE
        vgui_sample_common vgui::chart EnTT::EnTT ZLIB::ZLIB)
    set_target_properties(vgui_chart_test PROPERTIES LINKER_LANGUAGE CXX)
    add_test(NAME vgui_chart COMMAND vgui_chart_test)

    if(NOT VGUI_CORE_ONLY)
    add_executable(vgui_chart_render_test vgui_chart_render_test.cpp)
    target_link_libraries(vgui_chart_render_test PRIVATE
        vgui_sample_common vgui::chart libovg SDL3::SDL3 glm::glm-header-only)
    target_compile_definitions(vgui_chart_render_test PRIVATE
        VGUI_SOURCE_DIR="${VGUI_SOURCE_DIR}")
    add_test(NAME vgui_chart_render COMMAND vgui_chart_render_test)
    set_tests_properties(vgui_chart_render PROPERTIES
        SKIP_RETURN_CODE 77 FAIL_REGULAR_EXPRESSION "${VGUI_SPIRV_VALIDATION_ERROR}")
    endif()
endif()

if(NOT VGUI_CORE_ONLY)
add_custom_command(
    TARGET vgui_demo POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${VGUI_SOURCE_DIR}/sample/res
        $<TARGET_FILE_DIR:vgui_demo>/res
)
endif()
