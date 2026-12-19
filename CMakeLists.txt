cmake_minimum_required(VERSION 3.20)
project(fh2anna VERSION 1.3.0 LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# The platform (fh2mod_platform, DWrite.dll, and fh2mod_api): the submodule, or another checkout of it
# (-DFH2ANNA_PLATFORM=...). Fast & Furious needs its API 14 (fh2mod.h's game()); with an older one ANNA is FH2's alone.
set(FH2ANNA_PLATFORM "${CMAKE_SOURCE_DIR}/platform" CACHE PATH "The FH2 Mod Platform's source")
add_subdirectory(${FH2ANNA_PLATFORM} platform)

add_library(fh2anna SHARED src/fh2anna.cpp src/anna_xaml.cpp src/actions.cpp src/car.cpp src/drive.cpp src/pause.cpp src/lang.cpp src/voice.cpp src/cinematic.cpp src/textures.cpp src/game.cpp src/press_prompt.cpp
            ${FH2ANNA_PLATFORM}/third_party/minhook/src/hde/hde64.c src/resources.rc)
# HDE (MinHook's, BSD 2-Clause): game.cpp's instruction-by-instruction check in Fast & Furious
set_source_files_properties(${FH2ANNA_PLATFORM}/third_party/minhook/src/hde/hde64.c PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<BOOL:${MSVC}>>:-w>")
# rc files don't track what they embed
file(GLOB FH3_TEXTURES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/assets/*.swatchbin ${CMAKE_SOURCE_DIR}/assets/*.xaml)
set_source_files_properties(src/resources.rc PROPERTIES OBJECT_DEPENDS "${FH3_TEXTURES}")
target_include_directories(fh2anna PRIVATE include ${FH2ANNA_PLATFORM}/third_party/minhook/src)
target_link_libraries(fh2anna PRIVATE fh2mod_api user32 ole32 sapi)
set_target_properties(fh2anna PROPERTIES OUTPUT_NAME FH2ANNA PREFIX "")
target_compile_definitions(fh2anna PRIVATE FH2ANNA_VERSION="${PROJECT_VERSION}"
                           _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
if(MSVC)
    target_compile_options(fh2anna PRIVATE /W4 /utf-8)
else()
    # -fms-extensions: __try/__except around the calls into the game's UI code.
    target_compile_options(fh2anna PRIVATE -Wall -Wextra -fms-extensions -O2)
    target_link_options(fh2anna PRIVATE -static -s)
endif()
