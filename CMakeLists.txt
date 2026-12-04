cmake_minimum_required(VERSION 3.24)

project(dlssg_rdr2 LANGUAGES C CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
	message(FATAL_ERROR "This addon targets 64-bit Windows (RDR2.exe). Build it with MSVC x64.")
endif()
if(NOT MSVC)
	message(WARNING "The ReShade and NGX C++ interfaces use the MSVC ABI. Builds made with other compilers will not work in-game.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static runtime: the addon does not depend on a Visual C++ redistributable
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

# NVIDIA Streamline SDK: headers only (the binaries are installed next to the game, see README)
FetchContent_Declare(streamline
	GIT_REPOSITORY https://github.com/NVIDIA-RTX/Streamline.git
	GIT_TAG v2.14.16
	GIT_SHALLOW TRUE
	GIT_SUBMODULES ""
	SOURCE_SUBDIR do-not-configure)
FetchContent_Declare(vulkan_headers
	GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
	GIT_TAG v1.4.370
	GIT_SHALLOW TRUE
	SOURCE_SUBDIR do-not-configure)
FetchContent_Declare(minhook
	GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
	GIT_TAG v1.3.4
	GIT_SHALLOW TRUE
	SOURCE_SUBDIR do-not-configure)
FetchContent_MakeAvailable(streamline vulkan_headers minhook)

# MinHook (static)
add_library(minhook STATIC
	${minhook_SOURCE_DIR}/src/buffer.c
	${minhook_SOURCE_DIR}/src/hook.c
	${minhook_SOURCE_DIR}/src/trampoline.c
	${minhook_SOURCE_DIR}/src/hde/hde64.c)
target_include_directories(minhook PUBLIC ${minhook_SOURCE_DIR}/include)

add_library(dlssg_rdr2 SHARED
	src/addon.cpp
	src/common.cpp
	src/hooks.cpp
	src/input_copy.cpp
	src/ngx_hooks.cpp
	src/settings.cpp
	src/sl_bridge.cpp
	src/vk_hooks.cpp)

target_include_directories(dlssg_rdr2 PRIVATE
	src
	third_party/reshade/include
	third_party/imgui
	${streamline_SOURCE_DIR}/include
	${streamline_SOURCE_DIR}/external/ngx-sdk/include
	${vulkan_headers_SOURCE_DIR}/include)

target_compile_definitions(dlssg_rdr2 PRIVATE
	NOMINMAX
	WIN32_LEAN_AND_MEAN
	UNICODE
	_UNICODE
	VK_USE_PLATFORM_WIN32_KHR
	VK_NO_PROTOTYPES
	VK_ENABLE_BETA_EXTENSIONS)

if(MSVC)
	target_compile_options(dlssg_rdr2 PRIVATE /W3 /permissive- /utf-8 /Zc:__cplusplus /EHsc)
	target_link_options(dlssg_rdr2 PRIVATE /DEBUG:FULL /OPT:REF /OPT:ICF)
endif()

target_link_libraries(dlssg_rdr2 PRIVATE minhook)

# ReShade looks for *.addon64 files
set_target_properties(dlssg_rdr2 PROPERTIES
	OUTPUT_NAME "dlssg-rdr2"
	PREFIX ""
	SUFFIX ".addon64")
