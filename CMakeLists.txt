cmake_minimum_required(VERSION 3.24)
project(jagcc VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
if(MINGW)
  add_link_options(-static)
endif()
# Package version and commit for --version/--check-update (src/common/jagver.h); "dev" if not given
set(JAG_VERSION "dev" CACHE STRING "package version, e.g. 20261210-0052")
set(JAG_COMMIT "" CACHE STRING "git commit of the build")
add_compile_definitions(JAG_VERSION="${JAG_VERSION}" JAG_COMMIT="${JAG_COMMIT}")
include_directories(src)
add_library(jagver STATIC src/common/jagver_net.cpp)
if(WIN32)
  target_link_libraries(jagver PUBLIC winhttp)
endif()
link_libraries(jagver)

add_library(jccore STATIC
  src/mir.cpp
  src/timing.cpp
  src/front.cpp
  src/codegen.cpp
  src/sched.cpp
  src/regalloc.cpp
  src/program.cpp
  src/iss.cpp
  src/harness.cpp
  src/build.cpp src/advise.cpp)
target_include_directories(jccore PUBLIC src)
# jc libraries of the compiler (tri/quad, text, EEPROM, 3D camera) as text inside jagcc; regenerated when one of them changes
foreach(jclib poly text text_font eeprom camera)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/lib/jc/${jclib}.jc)
  file(READ ${CMAKE_CURRENT_SOURCE_DIR}/lib/jc/${jclib}.jc JC_LIB_TEXT)
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/gen/jc_${jclib}.inc.tmp "R\"JCLIB(${JC_LIB_TEXT})JCLIB\"\n")
  configure_file(${CMAKE_CURRENT_BINARY_DIR}/gen/jc_${jclib}.inc.tmp ${CMAKE_CURRENT_BINARY_DIR}/gen/jc_${jclib}.inc COPYONLY)
endforeach()
target_include_directories(jccore PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/gen)
if(MSVC)
  target_compile_options(jccore PRIVATE /W4 /utf-8)
else()
  target_compile_options(jccore PRIVATE -Wall -Wextra)
endif()

add_library(jcasm STATIC src/asm/jasm.cpp src/asm/expr.cpp src/asm/m68k.cpp src/asm/risc.cpp src/asm/objproc.cpp src/asm/listing.cpp
  src/asm/aout.cpp)
target_include_directories(jcasm PUBLIC src)
if(NOT MSVC)
  target_compile_options(jcasm PRIVATE -Wall -Wextra)
endif()
add_executable(jagasm src/asm/jagasm_main.cpp src/asm/opt.cpp)
target_link_libraries(jagasm PRIVATE jcasm jccore)

add_executable(jaglink src/link/jaglink.cpp)
add_executable(jagcart src/cart/jagcart.cpp)
add_executable(jagc src/c68/jagc_main.cpp src/c68/pp.cpp src/c68/parse.cpp src/c68/isel.cpp src/c68/ra.cpp src/c68/emit68.cpp)

add_executable(jagcc src/main.cpp)
target_link_libraries(jagcc PRIVATE jccore)

enable_testing()
add_executable(jccheck tests/check.cpp)
target_link_libraries(jccheck PRIVATE jccore)
target_compile_definitions(jccheck PRIVATE JC_TESTS="${CMAKE_CURRENT_SOURCE_DIR}/tests")
add_test(NAME jccheck COMMAND jccheck)
