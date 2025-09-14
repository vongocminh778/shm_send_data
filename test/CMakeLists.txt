cmake_minimum_required(VERSION 3.5)
project(test)

set(CMAKE_CXX_STANDARD 11)

# SHM ring with futex (zero-copy IPC)
add_executable(test_perf_shm_writer
    perf-shm-writer.cpp)
target_link_libraries(test_perf_shm_writer
    shm-ipc)

add_executable(test_perf_shm_reader
    perf-shm-reader.cpp)
target_link_libraries(test_perf_shm_reader
    shm-ipc)
