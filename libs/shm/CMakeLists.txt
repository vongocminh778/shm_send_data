cmake_minimum_required(VERSION 3.5)
project(shm-ipc)

set(CMAKE_CXX_STANDARD 11)

set(SOURCES
    shm_channel.cpp
)

add_library(${PROJECT_NAME} STATIC ${SOURCES})

target_include_directories(${PROJECT_NAME}
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

