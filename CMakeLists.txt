cmake_minimum_required(VERSION 3.16)

project(MusicSynthesizer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_executable(music_synthesizer main.cpp)
target_link_libraries(music_synthesizer PRIVATE Threads::Threads)

if(MSVC)
    target_compile_options(music_synthesizer PRIVATE /W4 /permissive-)
else()
    target_compile_options(music_synthesizer PRIVATE -Wall -Wextra -Wpedantic)
endif()

configure_file(notes_example.txt notes_example.txt COPYONLY)
