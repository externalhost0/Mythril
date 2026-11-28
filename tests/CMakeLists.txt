project(mythril_tests LANGUAGES CXX)

find_package(Python3 COMPONENTS Interpreter)
if(NOT Python3_Interpreter_FOUND)
    message(FATAL_ERROR "[Tests] Python 3 is needed to generate the sync tables, install Python 3 or configure with -DMYTH_BUILD_TESTS=OFF")
endif()

get_filename_component(_vk_include_parent "${Vulkan_INCLUDE_DIRS}" DIRECTORY)
find_file(MYTH_VK_XML vk.xml
        HINTS "${_vk_include_parent}/share/vulkan/registry" "${VULKAN_SDK_DIR}/share/vulkan/registry"
        NO_DEFAULT_PATH
        DOC "Vulkan registry vk.xml used to generate the sync tables for tests")
if(NOT MYTH_VK_XML)
    message(FATAL_ERROR "[Tests] vk.xml not found, set MYTH_VK_XML to the Vulkan SDK's share/vulkan/registry/vk.xml")
endif()

set(_gen_script "${CMAKE_CURRENT_SOURCE_DIR}/gen_sync_tables.py")
set(_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${_gen_dir}")
execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${_gen_script}" "${MYTH_VK_XML}" "${_gen_dir}/vk_sync_tables.h"
        RESULT_VARIABLE _gen_result
)
if(NOT _gen_result EQUAL 0)
    message(FATAL_ERROR "[Tests] gen_sync_tables.py failed on ${MYTH_VK_XML}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_gen_script}" "${MYTH_VK_XML}")
message(STATUS "[Tests] sync tables generated from ${MYTH_VK_XML}")

CPMAddPackage(
        NAME doctest
        GITHUB_REPOSITORY "doctest/doctest"
        GIT_TAG v2.4.12
)

add_executable(mythril_tests
        main.cpp
        test_buffer_barriers.cpp
        test_buffer_tracking.cpp
        test_graph_textures.cpp
        test_graph_schedule.cpp
        test_layout.cpp
        layout/layout_debug.cpp
        layout/layout_release.cpp
        test_push_layout.cpp
        test_texture_usage.cpp
)
target_include_directories(mythril_tests PRIVATE "${_gen_dir}" "${mythril_SOURCE_DIR}/lib")
target_link_libraries(mythril_tests PRIVATE mythril mythril-slang doctest::doctest)
target_compile_definitions(mythril_tests PRIVATE MYTH_PUSH_LAYOUT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/push_layout")
mythril_reflect_shaders(mythril_tests NAMESPACE shaders SOURCES push_layout/valid.slang push_layout/spec.slang push_layout/accel.slang)

add_test(NAME mythril_tests COMMAND mythril_tests)

add_executable(mythril_gpu_tests
        gpu/main.cpp
        gpu/test_push_roundtrip.cpp
        gpu/test_shader_reload.cpp
)
target_link_libraries(mythril_gpu_tests PRIVATE mythril doctest::doctest)
set(_gpu_spirv_dir "${CMAKE_CURRENT_BINARY_DIR}/gpu_spirv")
target_compile_definitions(mythril_gpu_tests PRIVATE MYTH_TEST_SPIRV_DIR="${_gpu_spirv_dir}")
mythril_reflect_shaders(mythril_gpu_tests NAMESPACE shaders SPIRV_DIR "${_gpu_spirv_dir}" SOURCES gpu/roundtrip.slang gpu/reload.slang UNTYPED_SOURCES gpu/reload_edit.slang gpu/reload_entry.slang gpu/reload_layout.slang gpu/reload_pointee.slang gpu/reload_reorder.slang gpu/reload_spec.slang gpu/reload_spec_wide.slang)
add_test(NAME mythril_gpu_tests COMMAND mythril_gpu_tests)
# CTXBuilder::DebugCallback tags every validation layer message with [Validation], so any message fails the run
set_tests_properties(mythril_gpu_tests PROPERTIES LABELS gpu SKIP_RETURN_CODE 77 FAIL_REGULAR_EXPRESSION "\\[Validation\\]")
