cmake_minimum_required(VERSION 3.16)
project(media_call VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(BUILD_SERVER "Build signaling server" ON)
option(BUILD_CLIENT "Build Qt client" ON)

if(BUILD_SERVER)
    add_subdirectory(callserver)
endif()

if(BUILD_CLIENT)
    add_subdirectory(callclient)
endif()
