set(SOURCE_LIST
include/cpu/arm.h
include/cpu/state.h
include/cpu/common.h
include/cpu/impl/dynarmic_cpu.h
include/cpu/disasm/functions.h
include/cpu/disasm/state.h

src/arm.cpp
src/disasm.cpp
src/cpu.cpp
src/dynarmic_cpu.cpp
)

add_library(
cpu
STATIC
${SOURCE_LIST}
)

source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SOURCE_LIST})

target_include_directories(cpu PUBLIC include)
if(SWITCH32)
	# The 32-bit build runs guest code on the CPU itself (no recompiler): guest
	# addresses are host addresses and the instruction sets are the same.
	enable_language(ASM)
	target_sources(cpu PRIVATE include/cpu/impl/native_cpu.h src/native_cpu.cpp src/native_switch.S)
	set_source_files_properties(include/cpu/impl/dynarmic_cpu.h src/dynarmic_cpu.cpp
		PROPERTIES HEADER_FILE_ONLY TRUE)
	target_compile_definitions(cpu PUBLIC VITA3K_NATIVE_CPU)
	target_link_libraries(cpu PUBLIC mem util)
	target_link_libraries(cpu PRIVATE capstone)
	return()
endif()
if(SWITCH)
	# dynarmic_cpu.cpp reads the shared Horizon code-memory region's per-Jit slice size
	# (oaknut::switch_detail::code_pool_slice_size) to set dynarmic's code_cache_size.
	target_include_directories(cpu PRIVATE ${CMAKE_SOURCE_DIR}/external/dynarmic/externals/oaknut/include)
endif()
target_link_libraries(cpu PUBLIC mem util)
target_link_libraries(cpu PRIVATE dynarmic capstone merry::mcl)
