cmake_minimum_required(VERSION 3.16)
project(LuaX_Runtime LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(LUAX_OPT_LEVEL "3" CACHE STRING "LuaX runtime optimization level")
option(LUAX_ALLOC_STATS "Enable LuaX allocation telemetry" OFF)
option(LUAX_SANITIZE "Enable AddressSanitizer and UBSan" OFF)
option(LUAX_NATIVE "Enable -march=native" OFF)
option(LUAX_LTO "Enable link-time optimization" OFF)

set(LUAX_RUNTIME_SOURCES
	lib/pool_allocator.cpp
	lib/lua_object.cpp
	lib/math.cpp
	lib/string.cpp
	lib/table.cpp
	lib/os.cpp
	lib/io.cpp
	lib/package.cpp
	lib/utf8.cpp
	lib/init.cpp
	lib/debug.cpp
	lib/coroutine.cpp
	lib/lua_capi.cpp
)

add_library(luax_runtime_objects OBJECT ${LUAX_RUNTIME_SOURCES})
target_include_directories(
	luax_runtime_objects PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(luax_runtime_objects PRIVATE
	"-O${LUAX_OPT_LEVEL}"
	-fno-semantic-interposition
)
if(LUAX_ALLOC_STATS)
	target_compile_definitions(luax_runtime_objects PUBLIC LUAX_ALLOC_STATS=1)
endif()
if(LUAX_SANITIZE)
	target_compile_options(luax_runtime_objects PRIVATE
		-fsanitize=address,undefined -fno-omit-frame-pointer)
endif()
if(LUAX_NATIVE)
	target_compile_options(luax_runtime_objects PRIVATE -march=native)
endif()
if(LUAX_LTO)
	set_property(
		TARGET luax_runtime_objects PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

add_library(luax_runtime STATIC $<TARGET_OBJECTS:luax_runtime_objects>)
target_include_directories(luax_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(luax_runtime PUBLIC dl pthread)
set_target_properties(luax_runtime PROPERTIES OUTPUT_NAME "luax_runtime")

add_library(luax_lua54 SHARED $<TARGET_OBJECTS:luax_runtime_objects>)
target_include_directories(luax_lua54 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(luax_lua54 PRIVATE dl pthread)
target_link_options(luax_lua54 PRIVATE
	"-Wl,-Bsymbolic-functions"
	"-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/tooling/lua54.map")
if(LUAX_SANITIZE)
	target_link_options(luax_lua54 PRIVATE -fsanitize=address,undefined)
endif()
if(LUAX_LTO)
	set_property(TARGET luax_runtime PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
	set_property(TARGET luax_lua54 PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()
set_target_properties(luax_lua54 PROPERTIES
	OUTPUT_NAME "lua5.4"
	VERSION "0.0.0"
	SOVERSION "0"
)

configure_file(
	pkgconfig/luax-lua5.4.pc.in
	${CMAKE_CURRENT_BINARY_DIR}/luax-lua5.4.pc
	@ONLY
)

include(GNUInstallDirs)
install(TARGETS luax_runtime luax_lua54
	ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
	LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES
	include/lua.h
	include/lauxlib.h
	include/lualib.h
	include/lua.hpp
	DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
install(
	FILES ${CMAKE_CURRENT_BINARY_DIR}/luax-lua5.4.pc
	DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)
