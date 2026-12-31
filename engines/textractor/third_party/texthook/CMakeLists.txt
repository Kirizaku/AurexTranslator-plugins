include_directories(. util minhook/include)

set(hde_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../../../include/hook/hde")
add_library(minhook STATIC
    minhook/src/buffer.c
    minhook/src/hook.c
    minhook/src/trampoline.c
)
target_include_directories(minhook PRIVATE "${hde_dir}")

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    target_sources(minhook PRIVATE "${hde_dir}/hde64.cpp")
	set(texthook_src
		main.cc
		texthook.cc
		hookfinder.cc
		engine/match.cc
		engine/match64.cc
		engine/native/pchooks.cc
		util/ithsys/ithsys.cc
		util/util.cc
	)
else()
    target_sources(minhook PRIVATE "${hde_dir}/hde32.cpp")
	set(texthook_src
		main.cc
		texthook.cc
		hookfinder.cc
		engine/engine.cc
		engine/match.cc
		engine/match32.cc
		engine/native/pchooks.cc
		util/util.cc
		util/ithsys/ithsys.cc
		util/disasm/disasm.cc
		util/memdbg/memsearch.cc
	)
endif()

add_library(texthook MODULE ${texthook_src})
# isn't there a better way to do this?
target_precompile_headers(texthook PRIVATE ../include/common.h)
target_link_libraries(texthook minhook)
