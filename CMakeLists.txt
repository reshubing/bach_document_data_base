cmake_minimum_required(VERSION 3.16)
project(Blend LANGUAGES CXX)

set(GFLAGS_USE_TARGET_NAMESPACE OFF)
find_package(gflags CONFIG QUIET)
find_package(Folly CONFIG REQUIRED)
find_package(Threads REQUIRED)

add_library(blend STATIC
    src/BloomFilter.cpp
    src/DB.cpp
    src/DocumentCollectionManager.cpp
    src/DocumentEntry.cpp
    src/DocumentSSTableBuilder.cpp
    src/DocumentSSTableParser.cpp
    src/FileManager.cpp
    src/FileReader.cpp
    src/FileReaderCache.cpp
    src/FileWriter.cpp
    src/MemoryManager.cpp
    src/Transaction.cpp
    src/Version.cpp
)
add_library(Blend::blend ALIAS blend)
target_compile_features(blend PUBLIC cxx_std_20)
target_compile_options(blend PUBLIC -mpopcnt -mbmi2)
target_include_directories(blend PUBLIC include third_party/dynamic_bitset/include)
target_link_libraries(blend PUBLIC Folly::folly Threads::Threads)

add_executable(blend_generate tools/synth/gen_synth_dataset.cpp)
target_link_libraries(blend_generate PRIVATE Threads::Threads)
target_compile_features(blend_generate PRIVATE cxx_std_20)
add_executable(blend_synth_check tools/synth/synth_check.cpp)
target_link_libraries(blend_synth_check PRIVATE Blend::blend)
target_include_directories(blend_synth_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

include(CTest)
if(BUILD_TESTING)
    foreach(test IN ITEMS disk_pipeline merge_update column_update active_shard_race)
        add_executable(test_${test} tests/test_${test}.cpp)
        target_link_libraries(test_${test} PRIVATE Blend::blend)
        target_include_directories(test_${test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_options(test_${test} PRIVATE -UNDEBUG)
        add_test(NAME ${test} COMMAND test_${test})
    endforeach()
endif()
