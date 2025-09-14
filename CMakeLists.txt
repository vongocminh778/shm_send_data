cmake_minimum_required(VERSION 3.5)
project(socket)

set(CMAKE_CXX_STANDARD 11)


# SHM IPC library only
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/libs/shm)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/test)
