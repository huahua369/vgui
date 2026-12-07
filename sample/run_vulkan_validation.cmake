cmake_minimum_required(VERSION 3.16)

# Preserve layer discovery paths, but not local settings that can suppress or
# redirect diagnostics. Use our own settings for this test process.
execute_process(COMMAND "${CMAKE_COMMAND}" -E environment OUTPUT_VARIABLE runner_environment)
string(REGEX MATCHALL "(^|\n)[a-zA-Z_][a-zA-Z_0-9]*=" env_names "${runner_environment}")
unset(runner_environment)
foreach(entry IN LISTS env_names)
    string(REGEX REPLACE "[\n=]" "" name "${entry}")
    string(TOUPPER "${name}" setting)
    if(setting MATCHES "^VK_(LAYER_|KHRONOS_VALIDATION_|VALIDATION_)" AND NOT setting STREQUAL "VK_LAYER_PATH")
        unset(ENV{${name}})
    endif()
endforeach()
unset(ENV{VK_INSTANCE_LAYERS})
set(ENV{VK_LAYER_SETTINGS_PATH} "${CMAKE_CURRENT_LIST_DIR}/fence_validation_layer_settings.txt")

# These GPU tests leave SDL debug mode off. Force the layer through the loader
# and require evidence that it really loaded, not just that the test returned 0.
set(ENV{VK_LOADER_LAYERS_ENABLE} "VK_LAYER_KHRONOS_validation")
set(ENV{VK_LOADER_LAYERS_DISABLE} "~implicit~")
set(ENV{VK_LOADER_DEBUG} "layer")
execute_process(COMMAND "${test_exe}" RESULT_VARIABLE result OUTPUT_VARIABLE log ERROR_VARIABLE log)
message("${log}")
if(NOT result STREQUAL "0")
    message(FATAL_ERROR "GPU test failed: ${result}")
endif()
if(NOT log MATCHES "Insert instance layer \"VK_LAYER_KHRONOS_validation\"")
    message(FATAL_ERROR "Vulkan loader did not load VK_LAYER_KHRONOS_validation")
endif()
if(log MATCHES "Validation Error:|VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR")
    message(FATAL_ERROR "Vulkan validation reported an error")
endif()
