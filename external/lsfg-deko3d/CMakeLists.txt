# LSFG 2x on deko3d and drako3d: compiles the shaders of Lossless.dll, and records the frame generation (bridge).
# Copyright 2026 Dolphin Emulator Project
# Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
# SPDX-License-Identifier: GPL-2.0-or-later
#
# LSFG_SPIRV_CROSS_COMMIT and LSFG_UAM_COMMIT name the versions its shader cache is for, LSFG_UAM_BRIDGE_DIR is the
# directory of uam_bridge.h.

configure_file(version.hpp.in "${CMAKE_CURRENT_BINARY_DIR}/include/lsfg/common/version.hpp" @ONLY)

add_library(lsfg-deko3d STATIC
	src/binding.cpp src/cache_format.cpp src/cache_load.cpp src/cache_store.cpp
	src/compile_uam.cpp src/dksh.cpp src/error.cpp src/image_graph.cpp
	src/layout.cpp src/pe_resources.cpp src/prepare.cpp src/schedule.cpp
	src/sha256.cpp src/shader_set.cpp src/spirv_module.cpp src/translate.cpp
	bridge/LSFGFrameGenerator.cpp bridge/LSFGShaders.cpp)
target_include_directories(lsfg-deko3d
	PUBLIC bridge
	PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/include" "${LSFG_UAM_BRIDGE_DIR}")
set_target_properties(lsfg-deko3d PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_compile_options(lsfg-deko3d PRIVATE -fexceptions)
target_link_libraries(lsfg-deko3d PUBLIC deko3d PRIVATE lsfg-shared spirv-cross-glsl uam)
