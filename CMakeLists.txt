cmake_minimum_required(VERSION 3.14)
project(ai_translator)

set(CMAKE_CXX_STANDARD 17)

# Add the llama.cpp library to our build
add_subdirectory(llama.cpp)

# 1. CLI Utility
add_executable(ai_translator main.cpp)
target_compile_options(ai_translator PRIVATE -fopenmp)
target_link_options(ai_translator PRIVATE -fopenmp)
target_link_libraries(ai_translator PRIVATE llama)

# 2. Standalone Windows GUI Desktop Application (Pure background, no CMD window)
add_executable(InstantSimplifier WIN32 win32_clipboard_translator.cpp)
target_compile_options(InstantSimplifier PRIVATE -fopenmp)
target_link_options(InstantSimplifier PRIVATE -fopenmp -mwindows)
target_link_libraries(InstantSimplifier PRIVATE llama user32 gdi32 shell32 comctl32)
