cmake_minimum_required(VERSION 3.16)
project(LuaX_Runtime LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(LUAX_RUNTIME_SOURCES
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

add_library(luax_lua54 SHARED ${LUAX_RUNTIME_SOURCES})
target_include_directories(luax_lua54 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(luax_lua54 PRIVATE -fno-semantic-interposition)
target_link_libraries(luax_lua54 PRIVATE dl pthread)
target_link_options(luax_lua54 PRIVATE
	"-Wl,-Bsymbolic-functions"
	"-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/tooling/lua54.map")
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
install(TARGETS luax_lua54 LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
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
