cmake_minimum_required(VERSION 3.21)
project(llm LANGUAGES C CXX VERSION 0.1.0)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# No C++ modules here: without this, CMake 4.x with clang/libc++ scans the std module sources on every build.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# ---------------------------------------------------------------- llama.cpp, pinned
# b13026 (commit 4f96610ea). Qwen4 needs commit 74e7f4465 "model: qwen4" (3 Dec 2026) or newer. Inkling-2 needs b12611 or newer, and its DSpark draft needs b12720 or newer.
# For offline builds point FETCHCONTENT_SOURCE_DIR_LLAMA_CPP at an unpacked copy (the dev preset does).
set(BUILD_SHARED_LIBS     OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_COMMON    ON  CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TOOLS     OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_MTMD      ON  CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES  OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TESTS     OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER    OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_UI        OFF CACHE BOOL "" FORCE)
set(LLAMA_OPENSSL         OFF CACHE BOOL "" FORCE)
option(LLM_VULKAN "GPU inference through Vulkan (off: CPU only, for build checks)" ON)
set(GGML_VULKAN ${LLM_VULKAN} CACHE BOOL "" FORCE)
set(GGML_BACKEND_DL       OFF CACHE BOOL "" FORCE)
set(GGML_CCACHE           OFF CACHE BOOL "" FORCE)  # MSYS2 ccache crashed the compiler (0xC0E90002)
set(GGML_OPENMP           ON  CACHE BOOL "" FORCE)  # as the official build; linked statically (libomp.a)

# OpenMP matters: with ggml's own thread pool instead, plain decode was 17 % slower (5.0 against 6.0 tokens/s,
# measured 2026-11-18). On MinGW, link its static library so that no libomp.dll has to ship with llm.
if(MINGW)
    find_library(LLM_OMP_STATIC NAMES libomp.a)
    if(LLM_OMP_STATIC)
        set(OpenMP_omp_LIBRARY ${LLM_OMP_STATIC} CACHE FILEPATH "" FORCE)
    endif()
endif()

include(FetchContent)
FetchContent_Declare(llama_cpp
    URL https://github.com/ggml-org/llama.cpp/archive/refs/tags/b13026.tar.gz
    URL_HASH SHA256=0c937cbac9db9f693bd29b778f88093c4e47dc2360a2fba4da227492f3a05af4
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(llama_cpp)

find_package(Threads REQUIRED)

# ---------------------------------------------------------------- server core, without HTTP
# llama.cpp's server keeps its logic (slots, prompt cache, speculative decoding, chat templates, tool-call parsing,
# images) in these files; the HTTP layer lives elsewhere and is not built. llm calls the route handlers in-process.
set(SRV ${llama_cpp_SOURCE_DIR}/tools/server)
add_library(llm_server_core STATIC
    ${SRV}/server-chat.cpp     ${SRV}/server-task.cpp    ${SRV}/server-queue.cpp
    ${SRV}/server-common.cpp   ${SRV}/server-decision.cpp ${SRV}/server-context.cpp
    ${SRV}/server-realtime.cpp ${SRV}/server-stream.cpp  ${SRV}/server-tools.cpp
    ${SRV}/server-mcp.cpp      ${SRV}/server-schema.cpp  ${SRV}/server-slot-sched.cpp)
target_include_directories(llm_server_core PUBLIC ${SRV} ${llama_cpp_SOURCE_DIR}/tools/mtmd ${llama_cpp_SOURCE_DIR})
target_link_libraries(llm_server_core PUBLIC llama-common mtmd Threads::Threads)

# ---------------------------------------------------------------- resources compiled into the binary
set(TEMPLATE_SRC ${CMAKE_CURRENT_SOURCE_DIR}/resources/chat_template.jinja)
set(PROMPT_SRC ${CMAKE_CURRENT_SOURCE_DIR}/resources/system_prompt.md)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${TEMPLATE_SRC} ${PROMPT_SRC})
file(READ ${TEMPLATE_SRC} LLM_CHAT_TEMPLATE)
file(READ ${PROMPT_SRC} LLM_SYSTEM_PROMPT)
configure_file(src/resources.h.in ${CMAKE_CURRENT_BINARY_DIR}/generated/resources.h @ONLY)

# ---------------------------------------------------------------- llm
add_executable(llm src/main.cpp src/host.cpp src/settings.cpp src/ipc.cpp src/owner.cpp
                   src/proc.cpp src/permissions.cpp src/tools.cpp src/agent.cpp src/handoff.cpp src/dirs.cpp src/memory.cpp
                   src/web.cpp src/pick.cpp src/check.cpp src/repomap.cpp src/repos.cpp
                   src/screen.cpp src/screen_win.cpp src/screen_x11.cpp src/screen_cli.cpp
                   src/lineedit.cpp src/term.cpp src/selftest.cpp src/tui.cpp src/tui_status.cpp src/pipeline.cpp
                   src/sha256.cpp src/fetch.cpp src/vault.cpp src/backlog.cpp src/daily.cpp src/supervisor.cpp)
target_include_directories(llm PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(llm PRIVATE llm_server_core)
if(MINGW)
    set(ZLIB_USE_STATIC_LIBS ON)  # one file to ship (see below)
endif()
find_package(ZLIB REQUIRED)  # PNG files of screenshots
target_link_libraries(llm PRIVATE ZLIB::ZLIB)
if(WIN32)
    target_link_libraries(llm PRIVATE ws2_32 winhttp dwmapi shell32)  # winhttp: web access through Windows' own HTTPS client
    # One file to ship: the C++ runtime is linked in. What stays dynamic is part of Windows (the C runtime, Winsock)
    # or of the GPU driver (vulkan-1.dll).
    if(MINGW)
        target_link_options(llm PRIVATE -static)
    endif()
endif()
target_compile_definitions(llm PRIVATE LLM_VERSION="${PROJECT_VERSION}")
if(NOT WIN32)
    find_package(CURL)  # web access; without it llm builds and runs, with the web tools switched off
    if(CURL_FOUND)
        target_link_libraries(llm PRIVATE CURL::libcurl)
        target_compile_definitions(llm PRIVATE LLM_HAVE_CURL)
    endif()
    # Window capture and input; without X11 llm builds and runs, with the window commands switched off.
    find_package(X11)
    if(X11_FOUND AND X11_XTest_FOUND)
        target_link_libraries(llm PRIVATE X11::X11 X11::Xtst)
        target_compile_definitions(llm PRIVATE LLM_HAVE_X11)
        if(X11_Xrandr_FOUND)
            target_link_libraries(llm PRIVATE X11::Xrandr)
            target_compile_definitions(llm PRIVATE LLM_HAVE_XRANDR)
        endif()
    endif()
endif()
# ---------------------------------------------------------------- install and package
# Only the "llm" component is installed or packed: llama.cpp's own install rules (static libraries, headers) would
# collide with a system llama.cpp. Install with `cmake --install BUILD --component llm`.
if(WIN32)
    install(TARGETS llm RUNTIME DESTINATION . COMPONENT llm)  # the Windows folder: llm.exe at its top
else()
    install(TARGETS llm RUNTIME COMPONENT llm)
endif()
if(UNIX AND NOT APPLE)
    # systemctl --user enable --now llm-host: the model stays loaded from login on.
    install(FILES packaging/llm-host.service DESTINATION lib/systemd/user COMPONENT llm)
endif()
if(WIN32)
    install(FILES packaging/windows/README.txt DESTINATION . COMPONENT llm)
endif()
set(CPACK_PACKAGE_NAME llm)
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_FILE_NAME "llm-${PROJECT_VERSION}-${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}")
set(CPACK_COMPONENTS_ALL llm)
set(CPACK_ARCHIVE_COMPONENT_INSTALL ON)  # only the components above, in one archive
set(CPACK_COMPONENTS_GROUPING ALL_COMPONENTS_IN_ONE)
set(CPACK_COMPONENT_INCLUDE_TOPLEVEL_DIRECTORY ON)  # unpacks into one llm-<version>-... folder
set(CPACK_GENERATOR ZIP)
include(CPack)
