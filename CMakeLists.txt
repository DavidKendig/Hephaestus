cmake_minimum_required(VERSION 3.21)
project(hephaestus C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(MSVC)
  add_compile_options(/W4 /WX /utf-8 /wd4100 /wd4996 /wd4200 /wd4204 /wd4221)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
  # static C runtime: the program needs no Visual C++ redistributable
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
  add_compile_options(-Wall -Wextra -Werror -Wno-unused-parameter)
  add_compile_definitions(_GNU_SOURCE _FILE_OFFSET_BITS=64)
endif()

option(HP_ASAN "Build with AddressSanitizer" OFF)
if(HP_ASAN)
  if(MSVC)
    add_compile_options(/fsanitize=address /Zi)
    add_link_options(/INCREMENTAL:NO)
  else()
    add_compile_options(-fsanitize=address,undefined -g)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

# the admin screen goes into the program
set(UI_FILES ui/index.html ui/app.css ui/app.js ui/icon.svg)
list(TRANSFORM UI_FILES PREPEND ${CMAKE_SOURCE_DIR}/)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/ui_files.c
  COMMAND ${CMAKE_COMMAND} -DOUT=${CMAKE_BINARY_DIR}/ui_files.c -DUI=${CMAKE_SOURCE_DIR}/ui -P ${CMAKE_SOURCE_DIR}/scripts/embed.cmake
  DEPENDS ${UI_FILES} scripts/embed.cmake VERBATIM)

# the server, shared with the tests
add_library(hp STATIC src/base.c src/sha256.c src/http.c src/hf.c src/prompt.c src/media.c src/model.c src/metrics.c src/contexts.c
  src/app.c src/mcp_server.c src/chat.c src/generate.c src/bench.c ${CMAKE_BINARY_DIR}/ui_files.c)
target_include_directories(hp PUBLIC src)
if(WIN32)
  target_sources(hp PRIVATE src/plat_win32.c src/https_win32.c)
  target_link_libraries(hp PUBLIC ws2_32 winhttp bcrypt psapi shell32 advapi32)
else()
  find_package(Threads REQUIRED)
  find_package(CURL REQUIRED)
  target_sources(hp PRIVATE src/plat_posix.c src/https_curl.c)
  target_link_libraries(hp PUBLIC Threads::Threads CURL::libcurl ${CMAKE_DL_LIBS} m)
endif()

# server and worker in one program
add_executable(hephaestus src/main.c src/worker.c src/engine_api.c src/worker_media.c)
target_include_directories(hephaestus PRIVATE third_party/llama.cpp/include third_party/stable-diffusion.cpp/include)
target_link_libraries(hephaestus hp)

enable_testing()
# Keep temporary models, logs and settings in this build, even for an out-of-tree build.
set(HP_TEST_DIR "${CMAKE_BINARY_DIR}/test-work")
find_program(HP_NODE node)
if(HP_NODE)
  add_test(NAME test_ui COMMAND "${HP_NODE}" "${CMAKE_SOURCE_DIR}/tests/test_ui.cjs" WORKING_DIRECTORY "${HP_TEST_DIR}")
endif()
foreach(f hf_qwen4_repo.json qwen4_prompts.json)
  configure_file("tests/data/${f}" "${HP_TEST_DIR}/tests/data/${f}" COPYONLY)
endforeach()
file(GLOB HP_TESTS CONFIGURE_DEPENDS tests/test_*.c)
foreach(src ${HP_TESTS})
  get_filename_component(name ${src} NAME_WE)
  add_executable(${name} ${src})
  target_link_libraries(${name} hp)
  if(name STREQUAL test_http)     # waits for real time limits, so its parts run side by side
    foreach(part serving limits stopping)
      add_test(NAME ${name}_${part} COMMAND ${name} ${part} WORKING_DIRECTORY "${HP_TEST_DIR}")
    endforeach()
  else()
    add_test(NAME ${name} COMMAND ${name} WORKING_DIRECTORY "${HP_TEST_DIR}")
  endif()
endforeach()
