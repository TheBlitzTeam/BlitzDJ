add_executable(BlitzDJTests CoreTests.cpp)

target_link_libraries(BlitzDJTests PRIVATE BlitzDJ::Core)
target_include_directories(BlitzDJTests PRIVATE "${BLITZDJ_SOURCE_DIR}" "${BLITZDJ_BZIP2_DIR}")

if(WIN32)
    target_compile_definitions(BlitzDJTests PRIVATE NOMINMAX)
endif()

blitzdj_copy_voice_runtime(BlitzDJTests)

add_test(NAME BlitzDJTests COMMAND BlitzDJTests)
